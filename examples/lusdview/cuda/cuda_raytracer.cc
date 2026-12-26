#include "optix_launch_abi.hh"
// SPDX-License-Identifier: Apache-2.0
#include "cuda_raytracer.hh"
#ifdef LUSD_LIGHT_VOLUME_HOST
#include <type_traits>
#include "external/lightrt/mtlxrender/vdb_volume.h"
#endif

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
#include "mtlx_graph_slots.hh"
#include "mtlx_graph_shapes.hh"
#include "rt_scene_build.hh"  // Node, Inst, HostScene, BuildHostScene (shared)
#include "subd_words.hh"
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
  float context[4];    // MaterialX time, frame, preview albedo or -1: paths blend by opacity, segment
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
  // WF2 traversal (optix_device.cu: __raygen__wf2_*).
  uintptr_t wf2State;
  uintptr_t wf2Rec;
  uintptr_t wf2QLean;
  uintptr_t wf2LeanCount;
  uintptr_t wf2QShadow;
  uintptr_t wf2ShadowCount;
  uintptr_t wf2Stop;
  uint32_t wf2Cap;
  uint32_t wf2Mode;
  uint32_t wf2Off[kOptixWf2OffsetCount];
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

// --subd-direct / --ribbon-curves (CudaRayTracer::setSubdDirect): programs
// compiled with LU_SUBD_DIRECT and LightRT's patch kernel as an NVRTC header.
bool g_cudaSubdDirect = false;
bool g_cudaCurveScalars = false;  // LU_CURVE_SCALARS, with the next
bool g_cudaMovingCurves = false;  // LU_MOVING_CURVES, implies the above
// The preview program is large, and at its natural register count few threads fit
// on the GPU, while the tree of moving curves mostly waits for memory. Bounding the
// registers made 1M segments trace 2.2 times as fast (8, 20 and 24 gain less).
constexpr char kMovingPreviewFlag[] = "-DLU_TRACE_MIN_BLOCKS=16";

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
                     const char* stage, const std::string& prefix = std::string()) {
  // Increment when the host/kernel launch ABI or packed GPU records change.
  // The source hash normally invalidates PTX, but an explicit schema keeps a
  // loadable kernel compiled against an older argument/record contract from
  // surviving an ABI migration through copied or otherwise stale caches.
  constexpr const char* kCacheSchema = "lusdview-cuda-ptx-v7";  // v7: unified WF2 variants
  uint64_t hash = UINT64_C(14695981039346656037);
  hash = HashBytes(hash, prefix.data(), prefix.size());
  hash = HashBytes(hash, kKernelSrc, std::strlen(kKernelSrc));
  const std::string settings = std::string(kCacheSchema) + ":" +
      std::to_string(nvrtcMajor) + "." +
      std::to_string(nvrtcMinor) + ":compute_" + std::to_string(compileArch) +
      ":--use_fast_math:" + stage;
  hash = HashBytes(hash, settings.data(), settings.size());
  for (const std::string& f : ExtraCompileFlags()) hash = HashBytes(hash, f.data(), f.size() + 1);
  if (g_cudaSubdDirect) {
    static const char kSubd[] = "-DLU_SUBD_DIRECT";
    hash = HashBytes(hash, kSubd, sizeof(kSubd));
#if !defined(_MSC_VER)
    hash = HashBytes(hash, kSubdKernelHdr, std::strlen(kSubdKernelHdr));
    hash = HashBytes(hash, kRibbonKernelHdr, std::strlen(kRibbonKernelHdr));
#endif
    if (g_cudaMovingCurves) hash = HashBytes(hash, kMovingPreviewFlag, sizeof(kMovingPreviewFlag));
    if (g_cudaCurveScalars) hash = HashBytes(hash, "-DLU_CURVE_SCALARS", 18);
    for (int i = 0; g_cudaMovingCurves && i < CudaMovingCurves::kHeaders; ++i) {
      const char* text = CudaMovingCurves::headers()[i];
      hash = HashBytes(hash, text, std::strlen(text) + 1);
    }
  }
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
// With WF2 on, stages 2-7 are its kernel programs (kWf2Stages).
struct KernelStage { const char* name; const char* define; const char* entry; };
constexpr KernelStage kKernelStages[] = {
    {"preview", "-DLU_STAGE_PREVIEW", "trace"},
    {"path", "-DLU_STAGE_PATH", "trace"},
};
constexpr int kWfPhaseStage = 2;
// Path tracing runs as the queue-driven wavefront (pt_wf2_*) by default:
// on an RTX 5060 Ti it took 0.43-0.75x the megakernel's time on every
// benchmark scene (doc/benchmarks.md). Scenes with splats or volumes, and
// the debug modes, still run the megakernel. LUSDVIEW_CUDA_WF2=0: always the
// megakernel.
// Set before compiling: the kernel holds media (LUSD_LIGHT_VOLUME).
bool g_cudaLightVolumes = false;
bool Wf2Enabled() {
  static const bool on = [] {
    const char* v = std::getenv("LUSDVIEW_CUDA_WF2");
    return !v || std::atoi(v) != 0;
  }();
  return on && !g_cudaLightVolumes;
}
// The path program also holds pt_wf2_init and pt_wf2_drain. Each other
// pt_wf2_* kernel is a program of its own (stages 2-7, in wfModules_[0..5]),
// so its callees are allocated registers for that kernel alone, not for the
// megakernel the path program also holds.
constexpr KernelStage kWf2Stages[] = {
    {"wf2-intersect", "-DLU_WF2_ONLY=1", "pt_wf2_intersect"},
    {"wf2-shade", "-DLU_WF2_ONLY=2", "pt_wf2_shade"},
    {"wf2-shadow", "-DLU_WF2_ONLY=3", "pt_wf2_shadow"},
    {"wf2-intersect-lean", "-DLU_WF2_ONLY=4", "pt_wf2_intersect_lean"},
    {"wf2-shadow-plain", "-DLU_WF2_ONLY=5", "pt_wf2_shadow"},
    {"wf2-regen", "-DLU_WF2_ONLY=6", "pt_wf2_regen"},
};
constexpr int kWf2StageCount = static_cast<int>(sizeof(kWf2Stages) / sizeof(kWf2Stages[0]));
constexpr int kMaxKernelStages = kWfPhaseStage + kWf2StageCount;
const KernelStage& StageAt(int i) {
  static const KernelStage kWf2Path = {"path-wf2", "-DLU_STAGE_PATH_WF2", "trace"};
  if (i == 1 && Wf2Enabled()) return kWf2Path;
  if (i >= kWfPhaseStage && Wf2Enabled()) return kWf2Stages[i - kWfPhaseStage];
  return kKernelStages[i];
}
int ActiveKernelStages() {
  if (Wf2Enabled()) return kWfPhaseStage + kWf2StageCount;
  return kWfPhaseStage;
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
                        std::string* ptx, std::string* log,
                        const std::vector<std::string>& defines = {}) {
  nvrtcProgram prog = nullptr;
#if defined(_MSC_VER)
  const bool subdDirect = false;  // the patch kernel header is not embedded
  const char* subdHdr[4] = {};
#else
  const bool subdDirect = g_cudaSubdDirect;
  const char* subdHdr[4] = {kSubdKernelHdr, kRibbonKernelHdr, CudaMovingCurves::headers()[0],
                            CudaMovingCurves::headers()[1]};
#endif
  const char* subdHdrName[4] = {"lightrt_subd_kernel.h", "lightrt_ribbon_kernel.h",
                                CudaMovingCurves::headerNames()[0],
                                CudaMovingCurves::headerNames()[1]};
  std::vector<const char*> headers, headerNames;
  if (subdDirect)
    for (int i = 0; i < (g_cudaMovingCurves ? 4 : 2); ++i) {
      headers.push_back(subdHdr[i]);
      headerNames.push_back(subdHdrName[i]);
    }
  if (std::strncmp(source, "#define LUSD_LIGHT_VOLUME", 25) == 0) {
    for (const char* text : {"\n", "typedef unsigned int uint32_t;\ntypedef unsigned long long uint64_t;\n", "\n"})
      headers.push_back(text);
    for (const char* name : {"math.h", "stdint.h", "tinyvdb_bricks_device.h"})
      headerNames.push_back(name);
  }
  if (nvrtcCreateProgram(&prog, source, sourceName, static_cast<int>(headers.size()),
                         headers.empty() ? nullptr : headers.data(),
                         headers.empty() ? nullptr : headerNames.data()) !=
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
  std::vector<const char*> opts = {arch.c_str(), "--use_fast_math", stage.define,
                                   "-DLU_GRAPH_SLOTTED", "-DLU_BVH_WIDE"};
  if (pathStage) opts.push_back("-DLU_PT_GLOBAL");
  for (const std::string& f : ExtraCompileFlags()) opts.push_back(f.c_str());
  for (const std::string& d : defines) opts.push_back(d.c_str());
  if (subdDirect) opts.push_back("-DLU_SUBD_DIRECT");
  if (subdDirect && g_cudaMovingCurves) {
    opts.push_back("-DLU_MOVING_CURVES");
    if (g_cudaCurveScalars) opts.push_back("-DLU_CURVE_SCALARS");
    const auto& extra = ExtraCompileFlags();
    if (std::strcmp(stage.name, "preview") == 0 &&
        std::none_of(extra.begin(), extra.end(), [](const std::string& f) {
          return f.find("LU_TRACE_MIN_BLOCKS") != std::string::npos;
        }))
      opts.push_back(kMovingPreviewFlag);
  }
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
    for (uintptr_t p : dLightVolumes_) cuMemFree(static_cast<CUdeviceptr>(p));
    dLightVolumes_.clear();
    moving_.releaseProgram();
    swept_.releaseDevice();
    freePrimaryPrograms();
    if (dPrimary_) cuMemFree(static_cast<CUdeviceptr>(dPrimary_));
    dPrimary_ = 0;
    primaryCap_ = 0;
    if (stream_) cuStreamDestroy(reinterpret_cast<CUstream>(stream_));
    if (hostOut_) cuMemFreeHost(hostOut_);
    if (module_) cuModuleUnload(reinterpret_cast<CUmodule>(module_));
    if (pathModule_) cuModuleUnload(reinterpret_cast<CUmodule>(pathModule_));
    for (void*& m : wfModules_) {
      if (m) cuModuleUnload(reinterpret_cast<CUmodule>(m));
      m = nullptr;
    }
    if (wf2Buffer_) cuMemFree(static_cast<CUdeviceptr>(wf2Buffer_));
    wf2Buffer_ = 0;
    wf2BufferBytes_ = 0;
    if (wf2HostStop_) cuMemFreeHost(wf2HostStop_);
    wf2HostStop_ = nullptr;
    for (void*& e : wf2Events_) {
      if (e) cuEventDestroy(reinterpret_cast<CUevent>(e));
      e = nullptr;
    }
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

bool CudaRayTracer::uploadLightVolumes(std::string* err) {
#ifdef LUSD_LIGHT_VOLUME_HOST
  if (!lightVolumes_ || !dLightVolumes_.empty()) return true;
  struct { LvScene s; LvLanes lanes[LV_MAX]; int maxEvents; } g;  // LusdVolumes
  const VdbVolumes& v = *static_cast<const VdbVolumes*>(lightVolumes_);
  std::memset(&g, 0, sizeof(g));
  g.s = v.lv;
  std::memcpy(g.lanes, lightVolumeLanes_, sizeof(g.lanes));
  g.maxEvents = lightVolumeEvents_;
  bool ok = true;
  const auto up = [&](auto*& p, size_t bytes) {
    if (!p || !bytes || !ok) return;
    CUdeviceptr d = 0;
    ok = cuMemAlloc(&d, bytes) == CUDA_SUCCESS;
    if (!ok) return;
    dLightVolumes_.push_back(static_cast<uintptr_t>(d));
    ok = cuMemcpyHtoD(d, p, bytes) == CUDA_SUCCESS;
    p = reinterpret_cast<std::remove_reference_t<decltype(p)>>(static_cast<uintptr_t>(d));
  };
  for (int i = 0; i < v.nfield; ++i) {
    const auto& q = v.field[i];
    // q.f points into v.lv; the same field of the copy.
    auto* f = reinterpret_cast<LvField*>(reinterpret_cast<char*>(&g.s) +
                                         (reinterpret_cast<const char*>(q.f) -
                                          reinterpret_cast<const char*>(&v.lv)));
    const size_t value = q.f->g.bits / 8u;
    up(f->g.top, size_t(q.tops) * 4);
    up(f->g.top_max, size_t(q.tops) * 4);
    up(f->g.child, size_t(q.nodes) * 4096 * 4);
    up(f->g.child_max, size_t(q.nodes) * 4096 * 4);
    up(f->g.data, size_t(q.bricks) * TVDB_BRICKS_VALUES * value);
    if (value < 4) up(f->g.range, size_t(q.bricks) * 2 * 4);
    up(f->dens, size_t(q.cells) * 4);
  }
  up(g.s.bb, size_t(g.s.bb_n) * 3 * 4);
  up(g.s.flame, size_t(g.s.nflame) * sizeof(LvFlame));
  // Each program has its own copy; the path program must hold one.
  bool bound = false;
  for (void* module : {pathModule_, module_}) {
    CUdeviceptr at = 0;
    size_t size = 0;
    if (!ok || !module ||
        cuModuleGetGlobal(&at, &size, reinterpret_cast<CUmodule>(module), "g_vol") != CUDA_SUCCESS)
      continue;
    ok = size == sizeof(g) && cuMemcpyHtoD(at, &g, sizeof(g)) == CUDA_SUCCESS;
    bound = ok && (bound || module == pathModule_);
  }
  if (!bound) {
    if (err) *err = ok ? "light volume records do not match the kernel"
                       : "out of GPU memory for the volumes; lower --volume-budget-mb";
    return false;
  }
  return true;
#else
  if (!lightVolumes_) return true;
  if (err) *err = "built without volume path tracing";
  return false;
#endif
}

// The curves of --moving-curves on the device; what the scene knows of them stays.
void CudaRayTracer::freeCurves() {
  const auto F = [](uintptr_t& p) { if (p) cuMemFree(static_cast<CUdeviceptr>(p)); p = 0; };
  for (int k = 0; k < 2; ++k) {
    if (curveValuesOwned_[k]) F(dCurveValues_[k]);
    dCurveValues_[k] = 0;
    curveValuesOwned_[k] = false;
  }
  F(dCurveMap_);
  F(dCurveRecords_);
  if (curveColorsOwned_) F(dCurveColors_);
  dCurveColors_ = 0;
  curveColorsOwned_ = false;
  curveMapLoaded_ = -1;
  curveBytes_ = 0;
  moving_.destroy();
  swept_.destroy();
}

void CudaRayTracer::freeScene() {
  auto F = [](uintptr_t& p) { if (p) { cuMemFree(static_cast<CUdeviceptr>(p)); p = 0; } };
  F(dTris_); F(dNrms_); F(dCols_); F(dGeo_); F(dEmask_); F(dMat_); F(dBackMat_);
  F(dMatPbr_); F(dMatBase_);
  F(dMatLightRt_); F(dMatGraph_); F(dGeomPropDesc_); F(dGeomPropValues_); F(dMatTex_);
  F(dMatTexParam_); F(dLightParams_);
  F(dTexels_); F(dTextures_); F(dUV_); F(dUV1_); F(dInfl_); F(dFace_); F(dDomW_); F(dDomJoint_);
  F(dBlasNodes_); F(dTlasNodes_); F(dInstances_); F(dOut_); F(dAccum_);
  F(dSubdWords_); F(dSubdBoxes_); F(dSubdMeshes_);
  freeCurves();
  layerRecords_.clear();
  layerMaterials_.clear();
  curveFull_ = CurveSource{};
  curveViewSet_ = curvesSwept_ = false;
  subdMeshCount_ = 0;
  subdEpsCone_ = -1.0f;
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
  F(dOptixWf2Raygen_);
  F(dOptixWf2Params_);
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
  // OptiX on a green-context-derived CUcontext (LUSDVIEW_CUDA_SM_COUNT) can
  // crash inside the driver (seen with 620.70: SIGSEGV in libnvoptix during
  // optixDeviceContextCreate), so the SM-limited path skips the OptiX probe
  // and runs the software BVH unless LUSDVIEW_CUDA_GREEN_OPTIX=1.
  const char* greenOptix = std::getenv("LUSDVIEW_CUDA_GREEN_OPTIX");
  const bool skipOptix = greenCtx_ != nullptr &&
                         !(greenOptix && std::strcmp(greenOptix, "1") == 0);
  if (skipOptix) {
    optixStatus_ = "skipped under the CUDA SM limit (green context; "
                   "LUSDVIEW_CUDA_GREEN_OPTIX=1 to probe)";
    LOGW("CUDA device %d OptiX transport probe: %s; software BVH remains active",
         device_, optixStatus_.c_str());
  } else if (optixRuntime_.attachCudaContext(ctx_, &optixError)) {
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

  // With media, the kernel is compiled after the text of their tracker.
  g_cudaLightVolumes = lightVolumeSource_ != nullptr;
  const std::string volumePrefix =
      lightVolumeSource_ ? "#define LUSD_LIGHT_VOLUME 1\n" + std::string(lightVolumeSource_) + "\n"
                         : std::string();
  const std::string cacheDirectory =
      cacheDirectory_.empty() ? DefaultCudaCacheDirectory() : cacheDirectory_;
  // Per stage: a validated cache hit, else NVRTC; the PTX JIT runs inside
  // cuModuleLoadData. Stages run on their own threads (context made current
  // on each), so the slowest stage sets the start-up time.
  struct StageResult {
    std::string cachePath, ptx, cubin, log;
    CUmodule module = nullptr;
    CUfunction function = nullptr;
    bool cached = false, rejected = false, ok = false;
  };
  StageResult results[kMaxKernelStages];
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
                                 StageAt(i).name, volumePrefix));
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
      r.rejected = true;
      std::remove(r.cachePath.c_str());
    }
    const std::string stageSource =
        volumePrefix.empty() ? std::string() : volumePrefix + kKernelSrc;
    if (!CompileKernelStage(volumePrefix.empty() ? kKernelSrc : stageSource.c_str(),
                            "trace.cu", compileArch, StageAt(i), &r.ptx, &r.log)) return;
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
  for (int k = 0; k < kWf2StageCount; ++k) wfModules_[k] = results[kWfPhaseStage + k].module;
  bindWf2();
  for (uint32_t& m : shadeOps_) m = ~0u;
  shadeSlots_ = 0;  // the all-ops shade program
  for (bool& u : travUnified_) u = false;
  regenNoVolumes_ = false;
  liveSource_ = false;
  kernelGeneration_ = 1;
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    const StageResult& r = results[i];
    if (r.cached) {
      LOGI("CUDA kernel stage %s: cache hit %s", StageAt(i).name,
           r.cachePath.c_str());
      continue;
    }
    if (r.cachePath.empty()) continue;
    if (r.rejected)
      LOGW("CUDA kernel stage %s: ignored invalid cache entry %s", StageAt(i).name,
           r.cachePath.c_str());
    std::string warning;
    if (WriteCacheFile(r.cachePath, r.ptx, &warning))
      LOGI("CUDA kernel stage %s: cached %s", StageAt(i).name, r.cachePath.c_str());
    else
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
  // Optional: the lean intersect's finish after a hardware traversal.
  wf2Hw_ = nullptr;
  {
    CUmodule lean = reinterpret_cast<CUmodule>(wfModules_[3]);
    CUfunction hw = nullptr, offsetsKernel = nullptr;
    CUdeviceptr offsets = 0;
    size_t offsetsBytes = 0;
    if (cuModuleGetFunction(&hw, lean, "pt_wf2_intersect_hw") == CUDA_SUCCESS &&
        cuModuleGetFunction(&offsetsKernel, lean, "pt_wf2_hw_offsets") == CUDA_SUCCESS &&
        cuLaunchKernel(offsetsKernel, 1, 1, 1, 1, 1, 1, 0, nullptr, nullptr, nullptr) ==
            CUDA_SUCCESS &&
        cuCtxSynchronize() == CUDA_SUCCESS &&
        cuModuleGetGlobal(&offsets, &offsetsBytes, lean, "luWf2HwOffsets") == CUDA_SUCCESS &&
        offsetsBytes == sizeof(wf2HwOffsets_) &&
        cuMemcpyDtoH(wf2HwOffsets_, offsets, sizeof(wf2HwOffsets_)) == CUDA_SUCCESS)
      wf2Hw_ = hw;
  }
  static const char* const kSortNames[3] = {"pt_wf2_hist", "pt_wf2_scan", "pt_wf2_scatter"};
  for (int k = 0; k < 3; ++k) {
    CUfunction f = nullptr;
    if (cuModuleGetFunction(&f, reinterpret_cast<CUmodule>(wfModules_[3]), kSortNames[k]) !=
        CUDA_SUCCESS)
      return;
    wf2Sort_[k] = f;
  }
  // The drain threshold: as many paths as pt_wf2_drain keeps resident on
  // the GPU (its occupancy times the SMs in use).
  CUfunction drain = nullptr;
  if (cuModuleGetFunction(&drain, reinterpret_cast<CUmodule>(pathModule_), "pt_wf2_drain") !=
      CUDA_SUCCESS)
    return;
  wf2Drain_ = drain;
  CUfunction gate = nullptr;
  if (cuModuleGetFunction(&gate, reinterpret_cast<CUmodule>(pathModule_), "pt_wf2_gate") !=
      CUDA_SUCCESS)
    return;
  wf2Gate_ = gate;
  if (!wf2HostStop_) {
    void* host = nullptr;
    if (cuMemAllocHost(&host, 2 * 2 * sizeof(unsigned)) != CUDA_SUCCESS) return;
    wf2HostStop_ = static_cast<unsigned*>(host);
  }
  for (void*& e : wf2Events_) {
    CUevent ev = nullptr;
    if (!e) {
      if (cuEventCreate(&ev, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) return;
      e = ev;
    }
  }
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

void* CudaRayTracer::loadStageProgram(const char* name, const char* stageName,
                                      const char* stageDefine,
                                      const std::vector<std::string>& defines,
                                      bool* cachedOut, const std::string& sourcePrefix) {
  const KernelStage stage = {stageName, stageDefine, ""};
  int nvrtcMajor = 0, nvrtcMinor = 0;
  nvrtcVersion(&nvrtcMajor, &nvrtcMinor);
  const std::string cacheDirectory =
      cacheDirectory_.empty() ? DefaultCudaCacheDirectory() : cacheDirectory_;
  const std::string ptxPath =
      cacheDirectory.empty()
          ? std::string()
          : JoinCachePath(cacheDirectory, CacheKey(nvrtcMajor, nvrtcMinor, compileArch_, name));
  const std::string cubinPath =
      ptxPath.empty() ? std::string() : ptxPath + ".sm" + std::to_string(deviceArch_) + ".cubin";
  std::string cubin, ptx, log, warning;
  bool cached = !cubinPath.empty() && ReadCacheFile(cubinPath, &cubin);
  if (!cached) {
    if (!(!ptxPath.empty() && ReadCacheFile(ptxPath, &ptx)) &&
        !CompileKernelStage((sourcePrefix + kKernelSrc).c_str(),
                            "trace.cu", compileArch_, stage, &ptx, &log,
                            defines)) {
      LOGW("CUDA program %s failed to compile:\n%s", name, log.c_str());
      return nullptr;
    }
    if (!ptxPath.empty()) WriteCacheFile(ptxPath, ptx, &warning);
    LinkPtxToCubin(ptx, deviceArch_, &cubin);
    if (!cubin.empty() && !cubinPath.empty()) WriteCacheFile(cubinPath, cubin, &warning);
  }
  CUmodule module = nullptr;
  if (cuModuleLoadData(&module, cubin.empty() ? static_cast<const void*>(ptx.c_str())
                                              : static_cast<const void*>(cubin.data())) !=
      CUDA_SUCCESS) {
    if (cached && !cubinPath.empty()) std::remove(cubinPath.c_str());
    LOGW("CUDA program %s did not load", name);
    return nullptr;
  }
  if (cachedOut) *cachedOut = cached;
  return module;
}

// The camera rays of the preview modes with moving curves as small programs
// (LU_STAGE_PRIMARY): few registers, so many more threads wait on the curves'
// tree at once than in the preview program, which then only shades the hits it
// finds in luPrimary. rest: the scene has other geometry, traced by the second
// program. Without them trace() traces its own camera rays.
// LUSDVIEW_CUDA_PRIMARY=0: off.
void CudaRayTracer::loadPrimaryPrograms(bool rest, bool rays, bool shadows) {
  const char* off = std::getenv("LUSDVIEW_CUDA_PRIMARY");
  if (liveSource_ || compileArch_ <= 0 || (off && std::atoi(off) == 0)) {
    freePrimaryPrograms();
    return;
  }
  static constexpr struct { const char *name, *define, *entry; } kPrograms[6] = {
      {"primary-curves", "-DLU_STAGE_PRIMARY=1", "primary_curves"},
      {"primary-rest", "-DLU_STAGE_PRIMARY=2", "primary_rest"},
      {"primary-rays", "-DLU_STAGE_PRIMARY=3", "primary_rays"},
      {"shadow-rays", "-DLU_STAGE_SHADOW", "shadow_rays"},
      {"shadow-rays-lean", "-DLU_STAGE_SHADOW", "shadow_rays"},
      {"preview-lean", "-DLU_STAGE_PREVIEW", "trace"}};
  const bool wanted[6] = {true, rest, rays, shadows && !sceneLean_, shadows && sceneLean_, sceneLean_};
  for (int k = 0; k < 6; ++k) {
    if (primaryKernels_[k] || !wanted[k]) continue;
    bool cached = false;
    CUmodule module = reinterpret_cast<CUmodule>(loadStageProgram(
        kPrograms[k].name, "primary", kPrograms[k].define,
        k >= 4 ? std::vector<std::string>{"-DLU_LEAN"} : std::vector<std::string>{}, &cached, std::string()));
    CUfunction function = nullptr;
    if (!module || cuModuleGetFunction(&function, module, kPrograms[k].entry) != CUDA_SUCCESS) {
      if (module) cuModuleUnload(module);
      freePrimaryPrograms();
      LOGW("CUDA --moving-curves: no %s program; the preview program traces the camera rays",
           kPrograms[k].name);
      return;
    }
    primaryModules_[k] = module;
    primaryKernels_[k] = function;
    LOGI("CUDA --moving-curves: %s program (%s)", kPrograms[k].name, cached ? "cached" : "compiled");
  }
}

// Hardware swept spheres for the camera rays of the moving curves, where the
// GPU has them. Without them primary_curves traces the rays.
// LUSDVIEW_CUDA_SWEPT_SPHERES=0: off.
void CudaRayTracer::createSweptSpheres(int triOffset, const std::vector<float>& clipValues) {
  const char* off = std::getenv("LUSDVIEW_CUDA_SWEPT_SPHERES");
  if (off && std::atoi(off) == 0) return;
  CUdevice device = 0;
  std::string why;
  if (cuCtxGetDevice(&device) != CUDA_SUCCESS ||
      !swept_.create(movingLayout_, clipValues, moving_.points(), device, triOffset, primaryCurves_[1], &why)) {
    LOGI("CUDA --moving-curves: no hardware swept spheres: %s", why.c_str());
    return;
  }
  // One copy of the points, segments and clip values for both, also if the hardware
  // then fails.
  moving_.share(swept_.points(), swept_.segments());
  if (dCurveValues_[1]) {
    const bool same = dCurveValues_[0] == dCurveValues_[1];
    const int owner = same ? 0 : 1;
    if (curveValuesOwned_[owner]) {
      cuMemFree(static_cast<CUdeviceptr>(dCurveValues_[owner]));
      curveBytes_ -= clipValues.size() * sizeof(float);
    }
    curveValuesOwned_[owner] = false;
    dCurveValues_[1] = static_cast<uintptr_t>(swept_.clipValues());
    if (same) dCurveValues_[0] = dCurveValues_[1];
  }
  poseSweptSpheres();
  if (swept_.active())
    LOGI("CUDA --moving-curves: camera and shadow rays on hardware swept spheres, %.1f MiB",
         double(swept_.deviceBytes()) / 1048576.0);
}

// The constants of approxPrimaryLayer, for the shader. False: these layers need the
// CUDA kernel, as rays are bent or tinted.
bool CudaRayTracer::setLayerMaterial(CudaSweptSpheres::LayerRecord* r, const float* pbr, const float* base,
                                     const float* lightRt) const {
  const bool openPbr = lightRt[51] > 0.5f;
  for (int c = 0; c < 3; ++c) {
    r->tint[c] = 0.35f * layerTint_[c] * (openPbr ? lightRt[c] * lightRt[3] : base[c]);
    r->glow[c] = pbr[2 + c];
  }
  r->tint[3] = layerTint_[3] * (openPbr ? lightRt[39] : pbr[5]);
  r->passes = lightRt[54] > 1.5f ? 1u : 0u;
  return !(lightRt[11] > 0.0f) && !(lightRt[60] * lightRt[62] > 0.0f) && !(lightRt[54] > 0.5f && lightRt[54] < 1.5f);
}

static bool MaterialTransmits(const float* lightRt);
static bool MaterialCutsHoles(const float* lightRt);
bool CudaRayTracer::RestIsOpaque(const HostScene& hs, size_t curvesFirst, size_t curvesCount, int curvesInstance) {
  for (size_t i = 0; i < hs.instances.size(); ++i)
    if (static_cast<int>(i) != curvesInstance && hs.instances[i].tint[3] < 1.0f) return false;
  std::vector<char> opaque(size_t(std::max(hs.numMats, 0)));
  for (size_t m = 0; m < opaque.size(); ++m) {
    const float* l = &hs.matLightRt[m * kLightRtOpenPBRFloats];
    opaque[m] = MaterialCutsHoles(l) || (!MaterialTransmits(l) && (l[51] > 0.5f ? l[39] : hs.matPbr[m * 6 + 5]) >= 1.0f);
  }
  const auto ok = [&](int m) { return m < 0 || m >= hs.numMats || opaque[size_t(m)]; };
  for (size_t t = 0; t < hs.mat.size(); ++t) {
    if (t >= curvesFirst && t < curvesFirst + curvesCount) continue;
    if (!ok(hs.mat[t]) || (!hs.backMat.empty() && !ok(hs.backMat[t]))) return false;
    for (size_t v = 0; v < 3; ++v)
      if (hs.cols[t * 12 + v * 4 + 3] < 1.0f) return false;
  }
  return true;
}

void CudaRayTracer::createSweptLayers(const HostScene& hs) {
  layerRecords_.clear();
  layerMaterials_.clear();
  if (!swept_.active() || !sceneTransmits_ || hs.numVols != 0 || pointCount_ != 0) return;
  std::copy(hs.instances[size_t(primaryCurves_[1])].tint, hs.instances[size_t(primaryCurves_[1])].tint + 4, layerTint_);
  std::string why = "a transparent mesh";
  bool ok = !primaryRest_ || RestIsOpaque(hs, size_t(curveFirstTri_), movingLayout_.records.size(), primaryCurves_[1]);
  if (ok) why = "a material that bends or tints rays, or has textures";
  const auto plain = [&](size_t m) {  // no textures, no graph
    for (size_t t = m * kRtMaterialTexSlots; t < (m + 1) * kRtMaterialTexSlots && t < hs.matTex.size(); ++t)
      if (hs.matTex[t] >= 0) return false;
    for (size_t route = 1; route <= size_t(kRtMaterialGraphOutputCount); ++route)
      if (m * kRtMaterialGraphFloats + route < hs.matGraph.size() && hs.matGraph[m * kRtMaterialGraphFloats + route] >= 0.0f)
        return false;
    return true;
  };
  for (size_t k = 0; ok && k < movingLayout_.records.size(); ++k) {
    const size_t t = size_t(curveFirstTri_) + k;
    const int m = hs.mat[t];
    CudaSweptSpheres::LayerRecord r{};
    std::copy(&hs.cols[t * 12], &hs.cols[t * 12] + 4, r.color);
    ok = m >= 0 && m < hs.numMats && plain(size_t(m)) && (hs.backMat.empty() || hs.backMat[t] < 0 || hs.backMat[t] == m) &&
         setLayerMaterial(&r, &hs.matPbr[size_t(m) * 6], &hs.matBase[size_t(m) * 3],
                          &hs.matLightRt[size_t(m) * kLightRtOpenPBRFloats]);
    layerRecords_.push_back(r);
    layerMaterials_.push_back(m);
  }
  if (ok && uploadSweptLayers(&why)) {
    LOGI("CUDA --moving-curves: rays through transparent curves on hardware swept spheres");
    return;
  }
  LOGI("CUDA --moving-curves: rays through transparent curves stay on CUDA: %s", why.c_str());
  layerRecords_.clear();
  layerMaterials_.clear();
}

// layerRecords_ (their materials) and the colours and values for the curves on the device.
bool CudaRayTracer::uploadSweptLayers(std::string* why) {
  for (size_t k = 0; k < layerRecords_.size(); ++k) {
    layerRecords_[k].segment = movingLayout_.records[k].firstSegment;
    layerRecords_[k].colors = movingLayout_.records[k].colorOffset;
  }
  const size_t colorBytes = curveColorBytes_;
  const size_t valueBytes = dCurveValues_[0] ? size_t(movingLayout_.pointCount) * sizeof(float) : 0;
  if (!swept_.createLayers(layerRecords_, static_cast<uint64_t>(dCurveColors_), colorBytes,
                           static_cast<uint64_t>(dCurveValues_[0]), valueBytes, why))
    return false;
  // One copy of the colours and values for both.
  if (colorBytes) {
    if (curveColorsOwned_) cuMemFree(static_cast<CUdeviceptr>(dCurveColors_));
    curveColorsOwned_ = false;
    dCurveColors_ = static_cast<uintptr_t>(swept_.layerColors());
    curveBytes_ -= colorBytes;
  }
  if (dCurveValues_[0] && curveValuesOwned_[0]) {
    cuMemFree(static_cast<CUdeviceptr>(dCurveValues_[0]));
    curveValuesOwned_[0] = false;
    dCurveValues_[0] = static_cast<uintptr_t>(swept_.layerValues());
    curveBytes_ -= valueBytes;
  }
  return true;
}

void CudaRayTracer::logCurveBytes() const {
  const double bytes = double(moving_.deviceBytes() + swept_.deviceBytes() + curveBytes_);
  LOGI("CUDA --moving-curves: %u segments, %.1f MiB (%.0f bytes per segment) before frame buffers%s",
       movingLayout_.segmentCount, bytes / 1048576.0, bytes / movingLayout_.segmentCount,
       swept_.active() ? "" : " and the tree");
}

// The curves of movingLayout_ on the device. points, or those of `scene`; values as
// in CurveSource.
bool CudaRayTracer::uploadCurves(const DrawScene* scene, const std::vector<float>& points,
                                 const std::vector<float> values[2], std::string* err) {
  if (!moving_.create(movingLayout_, compileArch_, stream_, err)) return false;
  float box[6];
  if (scene ? !PackMovingPoints(*scene, movingLayout_, moving_.staging(), box) : points.size() != size_t(movingLayout_.pointCount) * 4)
    return false;
  if (!scene) std::memcpy(moving_.staging(), points.data(), points.size() * sizeof(float));
  if (!moving_.pose(err)) return false;
  const auto up = [&](const void* from, size_t bytes, uintptr_t* to) {
    CUdeviceptr p = 0;
    CU_OK(cuMemAlloc(&p, std::max<size_t>(bytes, 1)), "cuMemAlloc(curves)");
    *to = static_cast<uintptr_t>(p);
    if (bytes) CU_OK(cuMemcpyHtoD(p, from, bytes), "cuMemcpyHtoD(curves)");
    curveBytes_ += bytes;
    return true;
  };
  curveColorBytes_ = movingLayout_.colors.size() * sizeof(uint16_t);
  curveColorsOwned_ = true;
  if (!up(movingLayout_.records.data(), movingLayout_.records.size() * sizeof(MovingCurveLayout::Record), &dCurveRecords_) ||
      !up(movingLayout_.colors.data(), curveColorBytes_, &dCurveColors_))
    return false;
  std::vector<uint16_t>().swap(movingLayout_.colors);
  for (int k = 0; k < 2; ++k) {
    if (values[k].empty()) continue;
    if (k == 1 && values[0].size() == values[1].size() &&
        std::memcmp(values[0].data(), values[1].data(), values[1].size() * sizeof(float)) == 0) {
      dCurveValues_[1] = dCurveValues_[0];
      continue;
    }
    curveValuesOwned_[k] = true;
    if (!up(values[k].data(), values[k].size() * sizeof(float), &dCurveValues_[k])) return false;
  }
  return true;
}

// curveFull_ for the view; all of it if hardly anything is left, as a tree needs two segments.
CurveSource CudaRayTracer::simplifiedCurves(const CurveView& view) const {
  CurveSource out;
  SimplifyCurves(curveFull_, view, &out);
  if (out.layout.segmentCount < 2) out = curveFull_;
  return out;
}

// --curve-lod: the strands with the detail this view needs, unless they have it.
bool CudaRayTracer::updateCurveLod(const float invViewProj[16], const float camPos[3], int w, int h, std::string* err) {
  if (curveFull_.layout.empty()) return true;
  const auto unproject = [&](float x, float y, float z, float out[3]) {
    float v[4];
    for (int r = 0; r < 4; ++r)
      v[r] = invViewProj[r] * x + invViewProj[4 + r] * y + invViewProj[8 + r] * z + invViewProj[12 + r];
    const float iw = std::fabs(v[3]) > 1e-30f ? 1.0f / v[3] : 1.0f;
    for (int c = 0; c < 3; ++c) out[c] = v[c] * iw;
  };
  const auto distance = [](const float* a, const float* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
  };
  // The size of a pixel at two depths: it grows with the distance, or not at all.
  float size[2], depth[2], center[2][3], right[3], corner[3];
  for (int k = 0; k < 2; ++k) {
    const float z = k ? 0.9f : 0.5f;
    unproject(0.0f, 0.0f, z, center[k]);
    unproject(2.0f / float(std::max(w, 1)), 0.0f, z, right);
    size[k] = distance(center[k], right);
    unproject(0.0f, 2.0f / float(std::max(h, 1)), z, right);
    size[k] = std::min(size[k], distance(center[k], right));
    depth[k] = distance(center[k], camPos);
  }
  CurveView view;
  std::copy(camPos, camPos + 3, view.eye);
  if (std::fabs(size[1] - size[0]) <= 1.0e-3f * size[0]) {
    view.base = curveLod_ * size[0];
  } else if (depth[0] > 0.0f) {
    // Away from the centre of the image the same distance is more pixels.
    unproject(1.0f, 1.0f, 0.5f, corner);
    const float cosine = depth[0] / std::max(distance(corner, camPos), depth[0]);
    view.perDistance = curveLod_ * size[0] / depth[0] * cosine * cosine;
  }
  if (!(view.base + view.perDistance > 0.0f)) return true;
  float outside = 0.0f, extent = 0.0f;
  for (int a = 0; a < 3; ++a) {
    const float d = std::max({curveFull_.bounds[a] - camPos[a], camPos[a] - curveFull_.bounds[3 + a], 0.0f});
    outside += d * d;
    extent = std::max(extent, curveFull_.bounds[3 + a] - curveFull_.bounds[a]);
  }
  view.margin = std::max(0.25f * std::sqrt(outside), 0.02f * extent);
  const CurveDisplay& c = curveDisplay_;
  for (int k = 0; k < 2; ++k) {
    float range = curveRange_[k][1] - curveRange_[k][0];
    if (k == 0 && c.haveRange) range = std::min(range, std::fabs(c.range[1] - c.range[0]));
    if (k == 1 && c.clip) range = std::min(range, std::fabs(c.clipRange[1] - c.clipRange[0]));
    if (k == 1 && c.trail > 0.0f) range = std::min(range, c.trail);
    view.valueStep[k] = range / (k ? 1024.0f : 256.0f);
    if (k == 1 && !c.clip && !(c.trail > 0.0f)) view.valueStep[k] = std::numeric_limits<float>::max();
  }
  const CurveView& have = curveView_;
  // Fewer pixels while the view is dragged are no reason for a new tree.
  const auto near = [](float want, float had) { return had <= 1.001f * want && want <= 4.001f * had; };
  if (curveViewSet_ && distance(camPos, have.eye) <= have.margin && near(view.base, have.base) &&
      near(view.perDistance, have.perDistance) && have.valueStep[0] <= 1.001f * view.valueStep[0] &&
      have.valueStep[1] <= 1.001f * view.valueStep[1])
    return true;

  const auto started = std::chrono::steady_clock::now();
  CurveSource curves = simplifiedCurves(view);
  const auto simplified = std::chrono::steady_clock::now();
  CU_OK(cuCtxSynchronize(), "cuCtxSynchronize");
  curveViewSet_ = false;  // on an error the next frame tries again
  freeCurves();
  movingLayout_ = std::move(curves.layout);
  if (!uploadCurves(nullptr, curves.points, curves.values, err)) {
    if (err && err->empty()) *err = "CUDA: --curve-lod: cannot upload the curves";
    return false;
  }
  if (curvesSwept_) {
    createSweptSpheres(curveFirstTri_, curves.values[1]);
    std::string why;
    if (!layerRecords_.empty() && (!swept_.active() || !uploadSweptLayers(&why))) {
      LOGI("CUDA --moving-curves: rays through transparent curves stay on CUDA: %s", why.c_str());
      layerRecords_.clear();
      layerMaterials_.clear();
    }
  }
  moving_.releaseStaging();
  curveView_ = view;
  curveViewSet_ = true;
  const auto ms = [](std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
  LOGI("CUDA --curve-lod: %u of %u segments (%.1f%%) for this view, %.1f ms to choose them and %.1f ms to build",
       movingLayout_.segmentCount, curveFull_.layout.segmentCount,
       100.0 * movingLayout_.segmentCount / curveFull_.layout.segmentCount, ms(simplified - started),
       ms(std::chrono::steady_clock::now() - simplified));
  logCurveBytes();
  return true;
}

void CudaRayTracer::poseSweptSpheres() {
  std::string why;
  if (!swept_.pose(moving_.points(), moving_.staging(), &why))
    LOGW("CUDA --moving-curves: %s; CUDA traces the rays", why.c_str());
}

void CudaRayTracer::freePrimaryPrograms() {
  for (int k = 0; k < 6; ++k) {
    if (primaryModules_[k]) {
      cuCtxSynchronize();
      cuModuleUnload(reinterpret_cast<CUmodule>(primaryModules_[k]));
    }
    primaryModules_[k] = primaryKernels_[k] = nullptr;
  }
}

// Points luPrimary of all programs at the frame's hit buffer (use), or the
// preview program's at null, so that trace() traces its own camera rays.
bool CudaRayTracer::preparePrimary(int w, int h, bool use, int lights, bool skip, bool layers,
                                   std::string* err) {
  CUdeviceptr previewVar = 0, primaryVar = 0;
  size_t bytes = 0;
  if (!module_ || cuModuleGetGlobal(&previewVar, &bytes, reinterpret_cast<CUmodule>(module_),
                                    "luPrimary") != CUDA_SUCCESS || bytes != sizeof(uint64_t))
    return !use;
  uint64_t hits = 0, rays = 0, rest = 0;
  if (use) {
    const size_t need = size_t(w) * size_t(h) * 20u;  // LuPrimaryHit
    std::string why;
    if (swept_.active() && primaryKernels_[2] && !swept_.frame(w, h, lights, layers, &rays, &hits, &why)) {
      LOGW("CUDA --moving-curves: %s; CUDA traces the rays", why.c_str());
      hits = rays = 0;
    }
    // The hits of other geometry behind the layers, if there is some: luBehind.
    const bool both = hits && layers && primaryRest_;
    if ((!hits || both) && primaryCap_ < need) {
      if (dPrimary_) cuMemFree(static_cast<CUdeviceptr>(dPrimary_));
      dPrimary_ = 0;
      primaryCap_ = 0;
      CUdeviceptr p = 0;
      CU_OK(cuMemAlloc(&p, need), "cuMemAlloc(primary hits)");
      dPrimary_ = static_cast<uintptr_t>(p);
      primaryCap_ = need;
    }
    if (!hits) hits = static_cast<uint64_t>(dPrimary_);
    if (both) rest = static_cast<uint64_t>(dPrimary_);
    for (void* m : primaryModules_) {
      if (!m) continue;
      CUmodule module = reinterpret_cast<CUmodule>(m);
      if (cuModuleGetGlobal(&primaryVar, &bytes, module, "luPrimary") != CUDA_SUCCESS ||
          bytes != sizeof(uint64_t))
        return false;
      CU_OK(cuMemcpyHtoD(primaryVar, &hits, sizeof(hits)), "cuMemcpyHtoD(luPrimary)");
      if (cuModuleGetGlobal(&primaryVar, &bytes, module, "luPrimaryRays") == CUDA_SUCCESS &&
          bytes == sizeof(rays))
        CU_OK(cuMemcpyHtoD(primaryVar, &rays, sizeof(rays)), "cuMemcpyHtoD(luPrimaryRays)");
      if (cuModuleGetGlobal(&primaryVar, &bytes, module, "luBehind") == CUDA_SUCCESS && bytes == sizeof(rest))
        CU_OK(cuMemcpyHtoD(primaryVar, &rest, sizeof(rest)), "cuMemcpyHtoD(luBehind)");
      if (cuModuleGetGlobal(&primaryVar, &bytes, module, "luPrimaryCurves") != CUDA_SUCCESS)
        continue;  // primary_rest does not read it
      if (bytes != sizeof(primaryCurves_)) return false;
      CU_OK(cuMemcpyHtoD(primaryVar, primaryCurves_, sizeof(primaryCurves_)),
            "cuMemcpyHtoD(luPrimaryCurves)");
    }
  }
  CU_OK(cuMemcpyHtoD(previewVar, &hits, sizeof(hits)), "cuMemcpyHtoD(luPrimary)");
  const uint64_t blocked = rays && lights ? hits + size_t(w) * size_t(h) * 20u : 0;
  const int skipCurves = rays && skip, shadowRest = primaryRest_;
  const uint64_t behind = rays && layers ? swept_.layers() : 0;
  const struct { const char* name; const void* value; size_t size; } shadow[] = {
      {"luShadowHits", &blocked, sizeof(blocked)}, {"luShadowRest", &shadowRest, sizeof(shadowRest)},
      {"luSkipCurves", &skipCurves, sizeof(skipCurves)}, {"luLayers", &behind, sizeof(behind)},
      {"luBehind", &rest, sizeof(rest)}};
  for (void* m : {module_, primaryModules_[5]})
    for (const auto& g : shadow) {
      if (!m) continue;
      if (cuModuleGetGlobal(&previewVar, &bytes, reinterpret_cast<CUmodule>(m), g.name) != CUDA_SUCCESS ||
          bytes != g.size) {
        if (m == module_) return false;
        continue;  // the lean program does not use it
      }
      CU_OK(cuMemcpyHtoD(previewVar, g.value, g.size), g.name);
    }
  return true;
}

// One launch's samples (cam.sampleBatch[0] per pixel) through the pt_wf2_*
// kernels. pt_wf2_init starts every pixel; then each iteration builds a
// kernel's queue from the slots' kind words (pt_wf2_compact, slot order)
// right before the kernel: intersect (lean, full) -> shade -> shadow ->
// regen. The host reads the intersect queues' sizes each iteration: none
// left ends the launch, few enough goes to pt_wf2_drain.
// The shade program built for the scene's graph ops only (as Cycles'
// per-scene kernel features): the interpreter's other ops are compiled out,
// a smaller and faster shade kernel. Cached on disk per op set; a failure
// keeps the all-ops program. LUSDVIEW_CUDA_WF2_SPECIALIZE=0: off.
// Recompiles WF2 program `stage` (wfModules_ index) with `defines` as `name`
// (cached like the init programs) and swaps it in. False, keeping the old
// program, when it doesn't compile, load or bind.
bool CudaRayTracer::respecializeWf2(int stage, const char* name,
                                    const std::vector<std::string>& defines,
                                    bool* cachedOut, const std::string& sourcePrefix) {
  CUmodule module = reinterpret_cast<CUmodule>(loadStageProgram(
      name, kWf2Stages[stage].name, kWf2Stages[stage].define, defines, cachedOut, sourcePrefix));
  if (!module) return false;
  cuCtxSynchronize();
  void* previous = wfModules_[stage];
  wfModules_[stage] = module;
  bindWf2();
  if (!wf2Ready_) {  // the new program does not bind: back to the old one
    cuModuleUnload(module);
    wfModules_[stage] = previous;
    bindWf2();
    return false;
  }
  cuModuleUnload(reinterpret_cast<CUmodule>(previous));
  return true;
}

void CudaRayTracer::specializeWf2Shade() {
  if (!wf2Ready_ || liveSource_ || !wfModules_[1] || compileArch_ <= 0) return;
  if (const char* e = std::getenv("LUSDVIEW_CUDA_WF2_SPECIALIZE"))
    if (std::atoi(e) == 0) return;
  if (std::equal(graphOps_, graphOps_ + 4, shadeOps_) && shadeSlots_ == graphSlots_ &&
      shadeShapeKey_ == graphShapeKey_)
    return;
  char name[140];
  std::snprintf(name, sizeof(name), "wf2-shade-ops-%08x%08x%08x%08x-s%d-g%016llx", graphOps_[3],
                graphOps_[2], graphOps_[1], graphOps_[0], graphSlots_,
                static_cast<unsigned long long>(graphShapeKey_));
  std::vector<std::string> defines;
  defines.push_back("-DLU_GRAPH_SLOTS=" + std::to_string(graphSlots_));
  for (int i = 0; i < 4; ++i) {
    char d[40];
    std::snprintf(d, sizeof(d), "-DLU_GOPS_%d=0x%08xu", i, graphOps_[i]);
    defines.emplace_back(d);
  }
  const auto started = std::chrono::steady_clock::now();
  bool cached = false;
  if (!respecializeWf2(1, name, defines, &cached, graphShapeSrc_)) {
    LOGW("CUDA WF2 shade specialization failed, keeping all graph ops");
    return;
  }
  std::copy(graphOps_, graphOps_ + 4, shadeOps_);
  shadeSlots_ = graphSlots_;
  shadeShapeKey_ = graphShapeKey_;
  LOGI("CUDA WF2 shade program for the scene's graph ops, %d value slots%s (%s, %.0f ms)",
       graphSlots_, graphShapeSrc_.empty() ? "" : ", compiled graph shapes", cached ? "cached" : "compiled",
       std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
           .count());
}

// One-loop (unified) two-level traversal, per WF2 program and scene. Lanes
// of a warp in different instances then run the same node code together.
// Measured on the compact BVH (RTX 5060 Ti, GPU time): shadow rays gain on
// every scene tried (-9..-36%); closest hit gains only with many instances
// (-36% at 257 instances, +27..50% on single-object scenes), and the full
// intersect (subsurface walks inside one object) loses. The unified stack
// packs leaf refs in 29 bits, so very large scenes keep the two-loop walk.
// LUSDVIEW_CUDA_TRAV_UNIFIED=0/1 forces it off/on for both programs.
static constexpr int kUnifiedClosestHitMinInstances = 64;

// pt_wf2_regen without the volume compositing trace when the scene has no
// volumes (graph scene: regen 43 -> 16 ms GPU time at 16 spp).
void CudaRayTracer::specializeWf2Regen() {
  if (!wf2Ready_ || liveSource_ || compileArch_ <= 0 || !wfModules_[5]) return;
  const bool want = numVols_ == 0;
  if (regenNoVolumes_ == want) return;
  std::vector<std::string> defines;
  if (want) defines.push_back("-DLU_NO_VOLUMES");
  const std::string name = std::string(kWf2Stages[5].name) + (want ? "-novol" : "");
  if (respecializeWf2(5, name.c_str(), defines, nullptr)) regenNoVolumes_ = want;
}

void CudaRayTracer::specializeWf2Traversal() {
  if (!wf2Ready_ || liveSource_ || compileArch_ <= 0) return;
  int force = -1;
  if (const char* e = std::getenv("LUSDVIEW_CUDA_TRAV_UNIFIED")) force = std::atoi(e) != 0;
  for (const std::string& f : ExtraCompileFlags())
    if (f.rfind("-DLU_TRAV_UNIFIED", 0) == 0) return;  // the flags decide
  // A moving curve's hit is the proxy's first triangle + its segment.
  const bool fits = triCount_ + std::max(movingLayout_.segmentCount, curveFull_.layout.segmentCount) < (size_t{1} << 26) && instCount_ < (1 << 26);
  // wfModules_: 2 shadow, 4 shadow-plain, 3 intersect-lean.
  const bool want[3] = {fits && force != 0, fits && force != 0,
                        fits && (force == 1 ||
                                 (force < 0 && instCount_ >= kUnifiedClosestHitMinInstances))};
  const int stages[3] = {2, 4, 3};
  for (int k = 0; k < 3; ++k) {
    const int st = stages[k];
    if (!wfModules_[st] || travUnified_[st] == want[k]) continue;
    std::vector<std::string> defines;
    if (want[k]) defines.push_back("-DLU_TRAV_UNIFIED=1");
    std::string name = std::string(kWf2Stages[st].name) + (want[k] ? "-unified" : "");
    if (respecializeWf2(st, name.c_str(), defines, nullptr)) travUnified_[st] = want[k];
  }
  LOGI("CUDA WF2 traversal: shadow %s, closest hit %s (%d instances)",
       travUnified_[2] ? "unified" : "two-loop", travUnified_[3] ? "unified" : "two-loop",
       instCount_);
}

// Sort the shade queue by material: LUSDVIEW_CUDA_WF2_SORT=1/0 forces it;
// by default on when two or more materials run graphs (a warp's paths
// would otherwise interpret several graphs one after another).
static bool Wf2SortShade(int graphMaterials) {
  if (const char* e = std::getenv("LUSDVIEW_CUDA_WF2_SORT")) return std::atoi(e) != 0;
  return graphMaterials >= 2;
}

// LUSDVIEW_CUDA_WF2_HWRT=1 (see wf2HardwareReady).
static bool Wf2HwrtRequested() {
  static const bool on = [] {
    const char* e = std::getenv("LUSDVIEW_CUDA_WF2_HWRT");
    return e && std::atoi(e) != 0;
  }();
  return on;
}

// WF2's closest-hit (lean intersect queue) and plain shadow rays on the
// RT cores (OptiX: __raygen__wf2_closest/_shadow over the scene's IAS) when
// the OptiX pipeline and acceleration structures are ready.
// LUSDVIEW_CUDA_WF2_HWRT=0/1.
void CudaRayTracer::setSubdDirect(bool on) {
  if (ctx_ && on != subdDirect_)
    LOGW("CUDA: --subd-direct must be set before the kernels are compiled");
  subdDirect_ = on;
  g_cudaSubdDirect = subdDirect_ || ribbonCurves_ || movingCurves_;
}

// --ribbon-curves rides on the same tagged-leaf machinery (LU_SUBD_DIRECT
// programs) as --subd-direct.
void CudaRayTracer::setRibbonCurves(bool on) {
  if (ctx_ && on != ribbonCurves_)
    LOGW("CUDA: --ribbon-curves must be set before the kernels are compiled");
  ribbonCurves_ = on;
  g_cudaSubdDirect = subdDirect_ || ribbonCurves_ || movingCurves_;
}

void CudaRayTracer::setMovingCurves(bool on) {
#if defined(_MSC_VER)
  if (on) LOGW("CUDA: --moving-curves is not available in MSVC builds");
  on = false;
#endif
  if (ctx_ && on != movingCurves_)
    LOGW("CUDA: --moving-curves must be set before the kernels are compiled");
  movingCurves_ = on;
  g_cudaMovingCurves = on;
  g_cudaSubdDirect = subdDirect_ || ribbonCurves_ || movingCurves_;
}

void CudaRayTracer::setCurveScalars(bool on) {
  if (ctx_ && on != g_cudaCurveScalars)
    LOGW("CUDA: --curve-color-by and --curve-clip-by must be set before the kernels are compiled");
  g_cudaCurveScalars = on;
}

// The clip range and colormap of the frame. writeSubdGlobals hands them to the programs.
bool CudaRayTracer::applyCurveDisplay(float timeCode, std::string* err) {
  if (!moving_.active()) return true;
  const CurveDisplay& c = curveDisplay_;
  float lo = c.clipRange[0], hi = c.clipRange[1];
  if (c.trail > 0.0f) {
    lo = c.clip ? std::max(lo, timeCode - c.trail) : timeCode - c.trail;
    hi = c.clip ? std::min(hi, timeCode) : timeCode;
  }
  const bool clip = dCurveValues_[1] && (c.clip || c.trail > 0.0f);
  moving_.setClip(clip ? dCurveValues_[1] : 0, lo, hi);
  swept_.setClip(clip, lo, hi);
  if (dCurveValues_[0] && curveMapLoaded_ != c.colormap) {
    std::vector<float> map(kCurveColormapSize * 4);
    FillCurveColormap(c.colormap, map.data());
    if (!dCurveMap_) {
      CUdeviceptr p = 0;
      CU_OK(cuMemAlloc(&p, map.size() * 4), "cuMemAlloc(colormap)");
      dCurveMap_ = static_cast<uintptr_t>(p);
    }
    CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dCurveMap_), map.data(), map.size() * 4), "cuMemcpyHtoD(colormap)");
    if (swept_.hasLayers() && !swept_.setColormap(map.data(), 0.0f, 0.0f)) {
      if (err) *err = "CUDA: colormap of the swept spheres";
      return false;
    }
    curveMapLoaded_ = c.colormap;
  }
  return true;
}

bool CudaRayTracer::updateMovingCurves(const DrawScene& scene, std::string* err, double* packMs) {
  if (!ctx_ || !moving_.active()) {
    if (err) *err = "no moving curves in the built scene";
    return false;
  }
  for (const DrawCurvesCPU& c : scene.curves)
    if (c.motion == CarrierMotion::Rebuild) {
      if (err) *err = "curves with normals move";
      return false;
    }
  float box[6];
  const auto started = std::chrono::steady_clock::now();
  if (!moving_.staging() || !PackMovingPoints(scene, movingLayout_, moving_.staging(), box)) {
    if (err) *err = "the strands changed or a position is not finite";
    return false;
  }
  if (packMs)
    *packMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  for (int a = 0; a < 3; ++a)
    if (box[a] < movingLayout_.box[a] || box[3 + a] > movingLayout_.box[3 + a]) {
      if (err) *err = "the curves left their box";
      return false;
    }
  CU_OK(cuCtxSetCurrent(reinterpret_cast<CUcontext>(ctx_)), "cuCtxSetCurrent(moving curves)");
  if (!moving_.pose(err)) return false;
  if (swept_.active()) poseSweptSpheres();
  return true;
}

// Whether the preview may trace rays on behind the surface.
static bool MaterialTransmits(const float* lightRt) {
  return lightRt[11] > 0.0f || lightRt[54] > 1.5f;
}
// Each takes 36 bytes per pixel; with more, CUDA traces all shadow rays.
constexpr int kMaxSweptShadowLights = 4;

// alphaMode mask, as the kernels' cutoutAllowsHit.
static bool MaterialCutsHoles(const float* lightRt) {
  return lightRt[54] > 0.5f && lightRt[54] < 1.5f;
}

// The first tree of a scene allocates it: the programs then need its addresses.
bool CudaRayTracer::buildCurveTree(std::string* err) {
  size_t bytes = 0;
  const unsigned char* view = static_cast<const unsigned char*>(moving_.view(&bytes));
  const std::vector<unsigned char> before(view, view + bytes);
  if (!moving_.tree(err)) return false;
  view = static_cast<const unsigned char*>(moving_.view(&bytes));
  return std::equal(before.begin(), before.end(), view, view + bytes) || writeSubdGlobals(err);
}

// The scene's patch arrays -> every program's luSubd* module globals (a
// program compiled without LU_SUBD_DIRECT has none and is skipped).
bool CudaRayTracer::writeSubdGlobals(std::string* err) {
  const uint64_t ptrs[3] = {static_cast<uint64_t>(dSubdWords_),
                            static_cast<uint64_t>(dSubdBoxes_),
                            static_cast<uint64_t>(dSubdMeshes_)};
  const char* names[3] = {"luSubdWords", "luSubdBoxes", "luSubdMeshes"};
  struct { uint64_t values, map; float lo, scale; int first, count; } color{};  // LuCurveColor
  const float* range = curveDisplay_.haveRange ? curveDisplay_.range : curveRange_[0];
  color.values = dCurveMap_ ? static_cast<uint64_t>(dCurveValues_[0]) : 0;
  color.map = static_cast<uint64_t>(dCurveMap_);
  color.lo = range[0];
  color.scale = range[1] != range[0] ? 1.0f / (range[1] - range[0]) : 0.0f;
  swept_.setColormap(nullptr, color.lo, color.scale);
  color.first = curveFirstTri_;
  color.count = static_cast<int>(movingLayout_.segmentCount);
  struct { uint64_t records, colors; int first, count, recordCount; } attributes{};  // LuCurveRecords
  if (moving_.active()) {
    attributes.records = static_cast<uint64_t>(dCurveRecords_);
    attributes.colors = static_cast<uint64_t>(dCurveColors_);
    attributes.first = curveFirstTri_;
    attributes.count = color.count;
    attributes.recordCount = static_cast<int>(movingLayout_.records.size());
  }
  std::vector<void*> mods{module_, pathModule_};
  mods.insert(mods.end(), std::begin(primaryModules_), std::end(primaryModules_));
  for (void* m : wfModules_) mods.push_back(m);
  for (void* m : mods) {
    if (!m) continue;
    CUmodule mod = reinterpret_cast<CUmodule>(m);
    for (int k = 0; k < 3; ++k) {
      CUdeviceptr var = 0;
      size_t bytes = 0;
      if (cuModuleGetGlobal(&var, &bytes, mod, names[k]) != CUDA_SUCCESS ||
          bytes != sizeof(uint64_t))
        continue;
      CU_OK(cuMemcpyHtoD(var, &ptrs[k], sizeof(uint64_t)), "cuMemcpyHtoD(subd globals)");
    }
    CUdeviceptr var = 0;
    size_t bytes = 0, viewBytes = 0;
    const void* view = moving_.view(&viewBytes);
    const uint64_t segs = moving_.segments();
    if (moving_.active() && cuModuleGetGlobal(&var, &bytes, mod, "luCv") == CUDA_SUCCESS &&
        bytes == viewBytes)
      CU_OK(cuMemcpyHtoD(var, view, viewBytes), "cuMemcpyHtoD(moving curves)");
    if (moving_.active() && cuModuleGetGlobal(&var, &bytes, mod, "luCvSegs") == CUDA_SUCCESS &&
        bytes == sizeof(segs))
      CU_OK(cuMemcpyHtoD(var, &segs, sizeof(segs)), "cuMemcpyHtoD(moving curves)");
    if (cuModuleGetGlobal(&var, &bytes, mod, "luCurveRecords") == CUDA_SUCCESS && bytes == sizeof(attributes))
      CU_OK(cuMemcpyHtoD(var, &attributes, sizeof(attributes)), "cuMemcpyHtoD(curve records)");
    const int transmits = sceneTransmits_ || sceneMaybeCutouts_ ? 1 : 0;
    if (cuModuleGetGlobal(&var, &bytes, mod, "luCurvesTransmit") == CUDA_SUCCESS && bytes == sizeof(transmits))
      CU_OK(cuMemcpyHtoD(var, &transmits, sizeof(transmits)), "cuMemcpyHtoD(curves transmit)");
    if (cuModuleGetGlobal(&var, &bytes, mod, "luCurveColors") == CUDA_SUCCESS && bytes == sizeof(color))
      CU_OK(cuMemcpyHtoD(var, &color, sizeof(color)), "cuMemcpyHtoD(curve colours)");
    if (cuModuleGetGlobal(&var, &bytes, mod, "luSubdMeshCount") == CUDA_SUCCESS &&
        bytes == sizeof(int))
      CU_OK(cuMemcpyHtoD(var, &subdMeshCount_, sizeof(int)), "cuMemcpyHtoD(subd count)");
  }
  return true;
}

// Pixel-footprint clip tolerance for patches: half the angle between the
// rays through two horizontally adjacent pixels at the center.
bool CudaRayTracer::writeSubdEpsCone(const float invViewProj[16], const float camPos[3],
                                     int w, std::string* err) {
  auto unproject = [&](float x, float y, float out[3]) {
    const float* m = invViewProj;
    float v[4];
    for (int r = 0; r < 4; ++r) v[r] = m[r] * x + m[4 + r] * y + m[8 + r] * 0.5f + m[12 + r];
    const float iw = std::fabs(v[3]) > 1e-30f ? 1.0f / v[3] : 1.0f;
    for (int c = 0; c < 3; ++c) out[c] = v[c] * iw - camPos[c];
    const float l = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    for (int c = 0; c < 3; ++c) out[c] = l > 0.0f ? out[c] / l : 0.0f;
  };
  float d0[3], d1[3];
  unproject(0.0f, 0.0f, d0);
  unproject(2.0f / float(std::max(w, 1)), 0.0f, d1);
  const float dx = d1[0] - d0[0], dy = d1[1] - d0[1], dz = d1[2] - d0[2];
  float cone = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
  if (!(cone > 0.0f && cone < 1.0f)) cone = 0.0f;
  std::vector<void*> mods{module_, pathModule_};
  mods.insert(mods.end(), std::begin(primaryModules_), std::end(primaryModules_));
  for (void* m : wfModules_) mods.push_back(m);
  for (void* m : mods) {
    if (!m) continue;
    CUdeviceptr var = 0;
    size_t bytes = 0;
    if (cuModuleGetGlobal(&var, &bytes, reinterpret_cast<CUmodule>(m), "luSubdEpsCone") ==
            CUDA_SUCCESS && bytes == sizeof(float))
      CU_OK(cuMemcpyHtoD(var, &cone, sizeof(float)), "cuMemcpyHtoD(luSubdEpsCone)");
  }
  subdEpsCone_ = cone;
  return true;
}

bool CudaRayTracer::wf2HardwareReady() const {
#if defined(LUSDVIEW_HAVE_OPTIX)
  return Wf2HwrtRequested() && !g_cudaSubdDirect && wf2Hw_ && optixRuntime_.pipelineReady() && optixIasHandle_ && dOptixSbt_ &&
         optixSbtHitCount_ > 0;
#else
  return false;
#endif
}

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
  const unsigned nKeys = static_cast<unsigned>(std::max(numMats_, 0)) + 1u;
  // Sort partitions: the smallest power of two from 256 slots up that keeps
  // the buckets within kMaxBuckets (one scan block walks them each bounce).
  constexpr size_t kMaxBuckets = 32768;
  unsigned partShift = 8;
  while (partShift < 31 && ((cap + (size_t{1} << partShift) - 1) >> partShift) * nKeys > kMaxBuckets &&
         (size_t{1} << partShift) < cap)
    ++partShift;
  const unsigned nBuckets =
      static_cast<unsigned>(((cap + (size_t{1} << partShift) - 1) >> partShift) * nKeys);
  const size_t need = stateBytes + recBytes + 2 * slotBytes + 6 * slotBytes + kCounters * 4 + 16 +
                      slotBytes + size_t{nBuckets} * 4u;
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
  // 4 words (LuWf2.stop): 0-1 the stop flags, 2 the environment weight
  // total pt_wf2_init leaves for later path starts.
  const uint64_t stop = counts + 4u * kCounters;
  const uint64_t keys = stop + 16u, hist = keys + slotBytes;
  static Wf2Desc desc;  // static: the copies below are asynchronous
  desc.state = state; desc.rec = rec; desc.sample = sample; desc.kind = kind;
  desc.qLean = queue[kLean]; desc.qFull = queue[kFull]; desc.qShade = queue[kShade];
  desc.qShadow = queue[kShadow]; desc.qDead = queue[kDead];
  desc.leanCount = count(kLean); desc.fullCount = count(kFull); desc.shadeCount = count(kShade);
  desc.shadowCount = count(kShadow); desc.deadCount = count(kDead);
  desc.cap = static_cast<unsigned>(cap);
  desc.leanOk = sceneMaybeCutouts_ ? 0 : 1;
  desc.tilesX = tilesX;
  desc.stop = stop;
  desc.key = keys;
  desc.hist = hist;
  desc.nKeys = nKeys;
  desc.partShift = partShift;
  desc.nBuckets = nBuckets;
  desc.pad = 0;
  // No drain with --moving-curves: pt_wf2_drain then adds wrong, run-dependent
  // radiance (seen on an RTX 3070; the cause inside the kernel is not known).
  // At 0 the queued kernels run every path to its end.
  desc.drainAt = movingCurves_ ? 0u : wf2DrainThreads_;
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
  // Hardware traversal: closest hits of the lean queue (scenes without
  // cutouts, as that queue), and shadow rays without cutouts or links.
  const bool hwClosest = wf2HardwareReady() && !sceneMaybeCutouts_;
  const bool hwShadow = hwClosest && !sceneShadowLinked_;
#if defined(LUSDVIEW_HAVE_OPTIX)
  const size_t rgHeader = OptixRuntime::sbtRecordHeaderBytes();
  if (hwClosest) {
    if (!dOptixWf2Raygen_) {
      std::vector<uint8_t> records;
      std::string rgErr;
      CUdeviceptr d = 0;
      if (!optixRuntime_.packWf2Raygen(&records, &rgErr) ||
          !ok(cuMemAlloc(&d, records.size()), "OptiX raygen records") ||
          !ok(cuMemcpyHtoD(d, records.data(), records.size()), "OptiX raygen records")) {
        if (d) cuMemFree(d);
        if (err && err->empty()) *err = "OptiX WF2 raygen records: " + rgErr;
        return false;
      }
      dOptixWf2Raygen_ = static_cast<uintptr_t>(d);
    }
    if (!dOptixWf2Params_) {
      CUdeviceptr d = 0;
      if (!ok(cuMemAlloc(&d, sizeof(OptixPreviewParams)), "OptiX WF2 params")) return false;
      dOptixWf2Params_ = static_cast<uintptr_t>(d);
    }
    static OptixPreviewParams hp;  // static: the copy below is asynchronous
    hp = OptixPreviewParams{};
    hp.traversable = optixIasHandle_;
    hp.wf2State = static_cast<uintptr_t>(state);
    hp.wf2Rec = static_cast<uintptr_t>(rec);
    hp.wf2QLean = static_cast<uintptr_t>(queue[kLean]);
    hp.wf2LeanCount = static_cast<uintptr_t>(count(kLean));
    hp.wf2QShadow = static_cast<uintptr_t>(queue[kShadow]);
    hp.wf2ShadowCount = static_cast<uintptr_t>(count(kShadow));
    hp.wf2Stop = static_cast<uintptr_t>(stop);
    hp.wf2Cap = static_cast<uint32_t>(cap);
    hp.wf2Mode = 1u;
    for (int i = 0; i < kOptixWf2OffsetCount; ++i) hp.wf2Off[i] = wf2HwOffsets_[i];
    if (!ok(cuMemcpyHtoDAsync(static_cast<CUdeviceptr>(dOptixWf2Params_), &hp, sizeof(hp),
                              stream),
            "OptiX WF2 params"))
      return false;
    if (!wf2HwLogged_) {
      wf2HwLogged_ = true;
      LOGI("CUDA WF2 traversal on the RT cores (OptiX): closest hit%s",
           hwShadow ? " and shadow rays" : " (shadow rays: software, the scene links lights)");
    }
  }
  auto optixRaygen = [&](int which, size_t width, const char* what) {
    std::string e;
    if (optixRuntime_.launchRaygen(reinterpret_cast<uintptr_t>(stream), dOptixWf2Params_,
                                   sizeof(OptixPreviewParams), dOptixWf2Raygen_ + which * rgHeader,
                                   dOptixSbt_, optixSbtMissOffset_, optixSbtHitOffset_,
                                   optixSbtHitStride_, optixSbtHitCount_,
                                   static_cast<unsigned>(width), &e))
      return true;
    if (err) *err = std::string("CUDA wavefront (wf2): ") + what + ": " + e;
    return false;
  };
#else
  auto optixRaygen = [&](int, size_t, const char*) { return false; };
#endif
  auto intersectLean = [&]() {
    if (!hwClosest) return launch1d(4, blocks1d, "intersect lean");
    return optixRaygen(0, cap, "OptiX closest hit") &&
           ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Hw_), blocks1d, 1, 1, 64, 1, 1, 0,
                             stream, args, nullptr),
              "intersect hw");
  };
  auto shadowRays = [&]() {
    if (!hwShadow) return launch1d(shadowKernel, 2 * blocks1d, "shadow");
    return optixRaygen(1, 2 * cap, "OptiX shadow");
  };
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
  // The stop flags first: the compactions below return while one is set.
  if (!ok(cuMemsetD32Async(static_cast<CUdeviceptr>(stop), 0, 2, stream), "reset") ||
      !ok(cuMemsetD32Async(static_cast<CUdeviceptr>(kind), 0, cap, stream), "reset") ||
      !ok(cuMemsetD32Async(static_cast<CUdeviceptr>(recFlags), 0, 2 * cap, stream), "reset") ||
      !reset(0, kCounters) ||
      !ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Kernels_[0]), gx, gy, 1, 8, 8, 1, 0,
                         stream, args, nullptr),
          "init") ||
      !regen() ||  // pixels whose first sample ended at once
      !intersectQueues())
    return false;
  // The host never waits between iterations: pt_wf2_gate decides on the
  // GPU when the drain takes over, and every kernel after that returns at
  // once. The host queues iterations in chunks and, while the GPU runs one
  // chunk, reads the stop flag the chunk before left: the stream never
  // empties, so a GPU shared with other work keeps this context's time
  // slices (a wait per iteration handed them away every bounce).
  const unsigned drainBlocks = (wf2DrainThreads_ + 63) / 64;
  const bool sorted = Wf2SortShade(graphMaterials_);
  auto plain = [&](int k, unsigned blocks, unsigned threads) {
    return ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Sort_[k]), blocks, 1, 1, threads, 1,
                             1, 0, stream, nullptr, nullptr),
              "sort");
  };
  auto shadeQueue = [&]() {
    if (!sorted) return compact(kind, kAll, kKindShade, cap, kShade);
    const unsigned blocks = static_cast<unsigned>((cap + 255) / 256);
    return ok(cuMemsetD32Async(static_cast<CUdeviceptr>(hist), 0, nBuckets, stream), "reset") &&
           plain(0, blocks, 256) && plain(1, 1, 1024) && plain(2, blocks, 256);
  };
  auto iteration = [&]() {
    return ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Gate_), 1, 1, 1, 1, 1, 1, 0, stream,
                             nullptr, nullptr),
              "gate") &&
           ok(cuLaunchKernel(reinterpret_cast<CUfunction>(wf2Drain_), drainBlocks, 1, 1, 64, 1, 1,
                             0, stream, args, nullptr),
              "drain") &&
           intersectLean() && launch1d(1, blocks1d, "intersect") &&
           reset(kShade, 2) && shadeQueue() &&
           launch1d(2, blocks1d, "shade") &&
           compact(recFlags, kRecEmit | kRecVisible, kRecEmit, 2 * cap, kShadow) &&
           shadowRays() && regen() && intersectQueues();
  };
  constexpr int kChunk = 4;
  for (int chunk = 0; chunk < (1 << 18); ++chunk) {
    for (int i = 0; i < kChunk; ++i)
      if (!iteration()) return false;
    const int slot = chunk & 1;
    CUevent ev = reinterpret_cast<CUevent>(wf2Events_[slot]);
    if (!ok(cuMemcpyDtoHAsync(wf2HostStop_ + 2 * slot, static_cast<CUdeviceptr>(stop), 4, stream),
            "stop") ||
        !ok(cuEventRecord(ev, stream), "event"))
      return false;
    if (chunk == 0) continue;
    const int prev = slot ^ 1;
    if (!ok(cuEventSynchronize(reinterpret_cast<CUevent>(wf2Events_[prev])), "sync")) return false;
    if (wf2HostStop_[2 * prev]) break;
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
  CUmodule modules[kMaxKernelStages] = {};
  CUfunction functions[kMaxKernelStages] = {};
  for (int i = 0; i < ActiveKernelStages(); ++i) {
    std::string ptx, log;
    if (i == 0 && g_cudaLightVolumes)
      source = "#define LUSD_LIGHT_VOLUME 1\n" + std::string(lightVolumeSource_) + "\n" + source;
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
  for (int k = 0; k < kWf2StageCount; ++k) {
    if (wfModules_[k]) cuModuleUnload(reinterpret_cast<CUmodule>(wfModules_[k]));
    wfModules_[k] = modules[kWfPhaseStage + k];
  }
  for (bool& u : travUnified_) u = false;
  regenNoVolumes_ = false;
  bindWf2();
  liveSource_ = true;  // shade specialization compiles the built-in source
  freePrimaryPrograms();  // built from the built-in source too
  for (uint32_t& m : shadeOps_) m = ~0u;
  shadeSlots_ = 0;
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
  if (!uploadLightVolumes(err)) return false;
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
                      purposeVisibleMask,
                      /*nativePointCarriers=*/true, /*skipGaussianPoints=*/false,
                      /*wideTexels=*/true, subdDirect_, ribbonCurves_,
                      movingCurves_ ? &movingLayout_ : nullptr)) {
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
  {
    // The kernels walk the compact BVH2 (WNode, LU_BVH_WIDE), whose instance
    // table points at the compact BLAS roots.
    std::vector<WNode> wideBlas, wideTlas;
    std::vector<Inst> wideInsts;
    std::string wideErr;
    if (!BuildWideBvhScene(hs, &wideBlas, &wideTlas, &wideInsts, &wideErr)) {
      if (err) *err = wideErr;
      return false;
    }
    if (!up(wideBlas.data(), wideBlas.size() * sizeof(WNode), &dBlasNodes_)) return false;
    if (!up(wideTlas.data(), wideTlas.size() * sizeof(WNode), &dTlasNodes_)) return false;
    if (!up(wideInsts.data(), wideInsts.size() * sizeof(Inst), &dInstances_)) return false;
  }
  if (movingCurves_ && !movingLayout_.empty()) {
    movingPurposeMask_ = purposeVisibleMask;
    CurveSource curves;
    for (int k = 0; k < 2; ++k) {
      PackCurveScalars(scene, movingLayout_, k == 1, &curves.values[k], curveRange_[k]);
      if (!curves.values[k].empty())
        LOGI("CUDA --moving-curves: %s values from %g to %g", k ? "clip" : "colour", curveRange_[k][0],
             curveRange_[k][1]);
    }
    bool packed = true;
    if (curveLod_ > 0.0f && movingLayout_.still) {
      curves.points.resize(size_t(movingLayout_.pointCount) * 4);
      packed = PackMovingPoints(scene, movingLayout_, curves.points.data(), curves.bounds);
      curves.layout = std::move(movingLayout_);
      curveFull_ = std::move(curves);
      // The camera is not known yet: something small, until the first frame.
      CurveView coarse;
      for (int a = 0; a < 3; ++a)
        coarse.base = std::max(coarse.base, 1.0e-3f * (curveFull_.bounds[3 + a] - curveFull_.bounds[a]));
      for (int k = 0; k < 2; ++k) coarse.valueStep[k] = 0.01f * (curveRange_[k][1] - curveRange_[k][0]);
      curves = CurveSource{};
      if (packed) curves = simplifiedCurves(coarse);
      movingLayout_ = std::move(curves.layout);
    } else if (curveLod_ > 0.0f) {
      LOGW("--curve-lod: only for curves that do not move; ignored");
    }
    if (!packed || !uploadCurves(curves.points.empty() ? &scene : nullptr, curves.points, curves.values, err)) {
      if (err && err->empty()) *err = "CUDA: cannot pack the moving curves";
      freeScene();
      return false;
    }
    primaryCurves_[0] = primaryCurves_[1] = -1;
    for (size_t b = 0; b * 4 + 3 < hs.subdBoxes.size(); ++b)
      if (hs.subdWords[hs.subdBoxes[b * 4] + 19] == kSubdKindMoving)
        primaryCurves_[0] = static_cast<int>(b);
    if (primaryCurves_[0] >= 0)
      curveFirstTri_ = static_cast<int>(hs.subdBoxes[size_t(primaryCurves_[0]) * 4 + 3]);
    for (size_t i = 0; primaryCurves_[0] >= 0 && i < hs.instancePrototype.size(); ++i)
      if (hs.prototypes[hs.instancePrototype[i]].triOffset ==
          hs.subdBoxes[size_t(primaryCurves_[0]) * 4 + 3])
        primaryCurves_[1] = static_cast<int>(i);
    sceneTransmits_ = false;
    for (int i = 0; i < hs.numMats; ++i)
      sceneTransmits_ = sceneTransmits_ || MaterialTransmits(&hs.matLightRt[size_t(i) * kLightRtOpenPBRFloats]);
    for (const Inst& i : hs.instances) sceneTransmits_ = sceneTransmits_ || i.tint[3] < 1.0f;
    // The primary programs do not test the curves for cutouts.
    primaryMaterials_.clear();
    bool cut = primaryCurves_[1] < 0;
    if (!cut) {
      const size_t first = static_cast<size_t>(curveFirstTri_);
      for (size_t t = first; t < first + movingLayout_.records.size(); ++t)
        for (int m : {hs.mat[t], hs.backMat.empty() ? -1 : hs.backMat[t]})
          if (m >= 0 && (primaryMaterials_.empty() || primaryMaterials_.back() != m))
            primaryMaterials_.push_back(m);
      std::sort(primaryMaterials_.begin(), primaryMaterials_.end());
      primaryMaterials_.erase(std::unique(primaryMaterials_.begin(), primaryMaterials_.end()),
                              primaryMaterials_.end());
      for (int m : primaryMaterials_)
        cut = cut || (m < hs.numMats &&
                      MaterialCutsHoles(&hs.matLightRt[size_t(m) * kLightRtOpenPBRFloats]));
    }
    if (cut) freePrimaryPrograms();
    else {
      createSweptSpheres(curveFirstTri_, curves.values[1]);
      curvesSwept_ = swept_.active();
      primaryRest_ = instCount_ > 1 || hs.subdBoxes.size() > 4;
      shadowLights_ = 0;
      for (int i = 0; i < hs.numLights; ++i) {
        const float* l = &hs.lightParams[size_t(i) * 80];
        shadowLights_ += int(l[0] + 0.5f) != 6 && (int(l[1] + 0.5f) & 2);
      }
      const char* lean = std::getenv("LUSDVIEW_CUDA_LEAN");
      sceneLean_ = !(lean && std::atoi(lean) == 0) && hs.numVols == 0 && pointCount_ == 0 &&
                   std::all_of(hs.matTex.begin(), hs.matTex.end(), [](int t) { return t < 0; });
      for (size_t m = 0; m < hs.matGraph.size(); m += kRtMaterialGraphFloats)
        for (int route = 1; route <= kRtMaterialGraphOutputCount; ++route)
          sceneLean_ = sceneLean_ && hs.matGraph[m + size_t(route)] < 0.0f;
      loadPrimaryPrograms(primaryRest_, swept_.active(),
                          swept_.active() && shadowLights_ > 0 && shadowLights_ <= kMaxSweptShadowLights);
      createSweptLayers(hs);
    }
  }
  if (moving_.active()) {
    if (movingLayout_.still) moving_.releaseStaging();
    if (!curveFull_.layout.empty())
      LOGI("CUDA --curve-lod: %u segments until the camera is known", movingLayout_.segmentCount);
    else
      logCurveBytes();
  }
  if (g_cudaCurveScalars && !dCurveValues_[0] && !dCurveValues_[1])
    LOGW("no visible Points or round curves have the primvar of --curve-color-by or --curve-clip-by");
  if (!hs.subdMeshes.empty()) {
    if (!up(hs.subdWords.data(), hs.subdWords.size() * sizeof(uint32_t), &dSubdWords_) ||
        !up(hs.subdBoxes.data(), hs.subdBoxes.size() * sizeof(uint32_t), &dSubdBoxes_) ||
        !up(hs.subdMeshes.data(), hs.subdMeshes.size() * sizeof(uint32_t), &dSubdMeshes_))
      return false;
    subdMeshCount_ = static_cast<int>(hs.subdMeshes.size() / 4);
    LOGI("CUDA %s: %d meshes, %zu patch boxes, %.1f MiB",
         subdDirect_ && ribbonCurves_ ? "--subd-direct/--ribbon-curves"
         : subdDirect_ ? "--subd-direct" : ribbonCurves_ ? "--ribbon-curves" : "--moving-curves",
         subdMeshCount_,
         hs.subdBoxes.size() / 4,
         double((hs.subdWords.size() + hs.subdBoxes.size() + hs.subdMeshes.size()) * 4) /
             1048576.0);
  }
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
  {
    // Slotted rows (LU_GRAPH_SLOTTED, every CUDA program): values in
    // liveness-allocated slots instead of one per node.
    std::vector<float> slotted(static_cast<size_t>(std::max(hs.numMats, 1)) * kSlottedGraphFloats);
    graphSlots_ = 1;
    for (int material = 0; material < hs.numMats; ++material) {
      const size_t base = static_cast<size_t>(material) * static_cast<size_t>(kRtMaterialGraphFloats);
      if (base + kRtMaterialGraphFloats > hs.matGraph.size()) break;
      graphSlots_ = std::max(graphSlots_, SlotMaterialGraph(&hs.matGraph[base], &slotted[static_cast<size_t>(material) * kSlottedGraphFloats]));
    }
    if (!up(slotted.data(), slotted.size() * sizeof(float), &dMatGraph_)) return false;
    // Compiled graph shapes for the shade program (LUSDVIEW_GRAPH_SHAPES=0
    // keeps the row interpreter).
    graphShapeSrc_.clear();
    graphShapeKey_ = 0;
    // LUSDVIEW_GRAPH_SHAPES=N caps the distinct shapes compiled (0 = none);
    // a scene with more keeps the interpreter.
    int maxShapes = 32;
    if (const char* e = std::getenv("LUSDVIEW_GRAPH_SHAPES")) maxShapes = std::atoi(e);
    if (maxShapes > 0)
      graphShapeSrc_ = BuildGraphShapeSource(slotted.data(), hs.numMats, maxShapes,
                                             &graphShapeKey_);
  }
  sceneHasMaterialGraphs_ = false;
  graphMaterials_ = 0;
  for (int material = 0; material < hs.numMats; ++material) {
    const size_t base = static_cast<size_t>(material) *
                        static_cast<size_t>(kRtMaterialGraphFloats);
    for (int route = 0; route < kRtMaterialGraphOutputCount; ++route) {
      if (hs.matGraph[base + 1u + static_cast<size_t>(route)] >= 0.0f) {
        sceneHasMaterialGraphs_ = true;
        ++graphMaterials_;
        break;
      }
    }
  }
  // The graph ops the scene's materials use (LU_GOPS_0..3 of a program
  // specialized to them).
  for (uint32_t& m : graphOps_) m = 0;
  for (int material = 0; material < hs.numMats; ++material) {
    const size_t base = static_cast<size_t>(material) * static_cast<size_t>(kRtMaterialGraphFloats);
    const int count = std::clamp(static_cast<int>(hs.matGraph[base]), 0,
                                 static_cast<int>(LIGHTUSD_GPU_GRAPH_MAX_NODES));
    for (int node = 0; node < count; ++node) {
      const int op = static_cast<int>(
          hs.matGraph[base + LIGHTUSD_GPU_GRAPH_HEADER_FLOATS +
                      static_cast<size_t>(node) * LIGHTUSD_GPU_GRAPH_NODE_FLOATS] + 0.5f);
      if (op >= 0 && op < 128) graphOps_[op >> 5] |= 1u << (op & 31);
    }
  }
  specializeWf2Shade();
  specializeWf2Traversal();
  specializeWf2Regen();
  // Any cutout test at all: a mask-mode material or a back-face material.
  sceneMaybeCutouts_ = false;
  for (int material = 0; material < hs.numMats; ++material) {
    const size_t l = static_cast<size_t>(material) * LIGHTUSD_GPU_OPENPBR_FLOATS + 54u;
    if (l < hs.matLightRt.size() && hs.matLightRt[l] > 0.5f && hs.matLightRt[l] < 1.5f)
      sceneMaybeCutouts_ = true;
  }
  for (int b : hs.backMat)
    if (b >= 0) { sceneMaybeCutouts_ = true; break; }
  // Shadow linking: a shadow ray then skips the instances not linked to
  // its light (occludedAnyHit), which the hardware shadow traversal does
  // not do.
  // (Masks carry a bit per existing light, 32 at most; past 32 a record
  // carries its light's links-all flag: treated as linked.)
  sceneShadowLinked_ = hs.numLights > 32;
  const uint32_t allLights =
      hs.numLights >= 32 ? 0xffffffffu : (uint32_t{1} << std::max(hs.numLights, 0)) - 1u;
  for (const Inst& instance : hs.instances)
    if ((instance.shadowLightMask & allLights) != allLights) { sceneShadowLinked_ = true; break; }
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
  // The GAS/IAS serve WF2's hardware traversal (LUSDVIEW_CUDA_WF2_HWRT=1) and
  // the OptiX preview transport, forced or chosen by Auto for a scene it can
  // trace. Otherwise nothing traces them: skip their VRAM and build time.
  const bool optixWanted =
      Wf2HwrtRequested() || rtBackend_ == CudaRtBackend::Optix ||
      (rtBackend_ == CudaRtBackend::Auto && !sceneHasMaterialGraphs_ && pointCount_ == 0 &&
       (numVols_ == 0 || sceneAllLevelSetVolumes_));
  if (!optixWanted && optixRuntime_.attached())
    optixStatus_ = "OptiX acceleration not built (software BVH covers this scene; "
                   "LUSDVIEW_CUDA_WF2_HWRT=1 builds it)";
  if (optixWanted && optixRuntime_.attached() && triCount_ > 0) {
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
            static_cast<uint32_t>(hs.instances[i].instId & ~kInstCullBack);
        instanceInputs[i].cullBack =
            (hs.instances[i].instId & kInstCullBack) != 0;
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
  sceneTransmits_ = sceneTransmits_ || MaterialTransmits(lightRt);
  bool layersOk = true, layersChanged = false;
  if (!layerRecords_.empty() && primaryRest_ && !MaterialCutsHoles(lightRt) &&
      std::find(layerMaterials_.begin(), layerMaterials_.end(), materialId) == layerMaterials_.end() &&
      (MaterialTransmits(lightRt) || (lightRt[51] > 0.5f ? lightRt[39] : pbr[5]) < 1.0f)) {
    layersOk = false;  // a mesh that rays pass now
    layersChanged = true;
  }
  for (size_t k = 0; k < layerRecords_.size(); ++k)
    if (layerMaterials_[k] == materialId) {
      layersOk = setLayerMaterial(&layerRecords_[k], pbr, base, lightRt) && layersOk;
      layersChanged = true;
    }
  // From here on CUDA traces them, if the shader cannot.
  if (layersChanged && (!layersOk || !swept_.setLayerRecords(layerRecords_))) {
    layerRecords_.clear();
    layerMaterials_.clear();
  }
  // The primary programs do not test the curves for cutouts.
  if (MaterialCutsHoles(lightRt) &&
      std::find(primaryMaterials_.begin(), primaryMaterials_.end(), materialId) !=
          primaryMaterials_.end())
    freePrimaryPrograms();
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
  {
    // Same topology, so the compact copies keep their sizes.
    std::vector<WNode> wideBlas, wideTlas;
    std::vector<Inst> wideInsts;
    if (!BuildWideBvhScene(hs, &wideBlas, &wideTlas, &wideInsts, err)) return false;
    CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dBlasNodes_), wideBlas.data(),
                       wideBlas.size() * sizeof(WNode)),
          "cuMemcpyHtoD(refit BLAS)");
    CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dTlasNodes_), wideTlas.data(),
                       wideTlas.size() * sizeof(WNode)),
          "cuMemcpyHtoD(refit TLAS)");
    CU_OK(cuMemcpyHtoD(static_cast<CUdeviceptr>(dInstances_), wideInsts.data(),
                       wideInsts.size() * sizeof(Inst)),
          "cuMemcpyHtoD(refit instances)");
  }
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
            static_cast<uint32_t>(hs.instances[i].instId & ~kInstCullBack);
        instanceInputs[i].cullBack =
            (hs.instances[i].instId & kInstCullBack) != 0;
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
  // Every frame: programs can be recompiled (WF2 specialization, live
  // reload) after the scene upload, and the clip tolerance follows the view.
  if ((movingCurves_ || ((subdDirect_ || ribbonCurves_) && subdMeshCount_ > 0)) &&
      (!updateCurveLod(invViewProj, camPos, w, h, err) || !applyCurveDisplay(sceneFrame, err) || !writeSubdGlobals(err) || !writeSubdEpsCone(invViewProj, camPos, w, err)))
    return false;
#if defined(LUSDVIEW_HAVE_OPTIX)
  // Only when OptiX renders: a launch that faults invalidates the CUDA context,
  // and the shared software-BVH kernels then fail with it.
  if (rtBackend_ == CudaRtBackend::Optix && !optixCameraProbeDone_ &&
      optixIasHandle_ && dOptixSbt_) {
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
      LOGW("OptiX real-camera traversal failed: %s",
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
    if (!pathTrace->previewGlass) cam.context[2] = -1.0f;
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
  const bool primary = primaryKernels_[0] && moving_.active() && !pointPaging_ &&
                       StageKernel(cam) == kernel_;
  // On swept spheres, the curves' own tree is only for the rays that stay on
  // CUDA: ambient occlusion (24), traversal cost (27) and soft shadow (28), those
  // through transparent surfaces unless the shader can shade them (createSweptLayers),
  // and the shadows of too many lights.
  const bool swept = primary && swept_.active() && primaryKernels_[2];
  const bool shadowsFit = !shadowLights_ || primaryKernels_[3] || primaryKernels_[4];
  const bool sweptLayers = swept && sceneTransmits_ && renderMode == 0 && !layerRecords_.empty() &&
                           (!primaryRest_ || primaryKernels_[1]) && shadowsFit;
  const bool noTree = swept && (!sceneTransmits_ || sweptLayers) && renderMode != 24 && renderMode != 27 && renderMode != 28 &&
                      shadowsFit;
  const int sweptShadows = noTree ? shadowLights_ : 0;
  if (movingCurves_ && moving_.active() && !noTree && !buildCurveTree(err)) return false;
  if (movingCurves_ && !preparePrimary(w, h, primary, sweptShadows, noTree, sweptLayers, err)) {
    if (err && err->empty()) *err = "CUDA: the primary ray program does not fit the preview program";
    return false;
  }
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
  if (rtBackend_ == CudaRtBackend::SoftwareBvh) {
    optixFallbackReason_ = "software BVH explicitly selected";
  } else if (rtBackend_ == CudaRtBackend::Auto) {
    optixFallbackReason_ = productionPath
        ? "production path tracing uses the shared path tracer"
        : "preview/AOV use the shared kernels (--cuda-rt-backend optix forces OptiX)";
  }
  // Auto keeps production path tracing on the shared path tracer (the HIP
  // and Vulkan kernels' integrator, WF2 by default): optix_device.cu's own
  // path mode is a simplified integrator without transmission, the OpenPBR
  // coat/opacity/subsurface model or the clear colour, so a scene without
  // MaterialX graphs rendered differently from every other backend. Preview
  // and AOV modes went the same way: optix_device.cu's shading drifted from
  // the shared kernels (flat material colours, no thin-lens DOF, one sample
  // per pixel, no normal/occlusion textures), so Auto now renders them with
  // the shared kernels too. OptiX's RT cores serve the shared path tracer
  // through LUSDVIEW_CUDA_WF2_HWRT=1, and --cuda-rt-backend optix still
  // forces this separate renderer.
  const bool useOptix = !lightVolumes_ && rtBackend_ == CudaRtBackend::Optix;
  if (useOptix && (subdDirect_ || ribbonCurves_ || movingCurves_)) {
    if (err) *err = "--cuda-rt-backend optix cannot trace --subd-direct / --ribbon-curves / --moving-curves "
                    "(no patch leaves in OptiX); use auto or software";
    return false;
  }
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
    // The path program's copy, and each pt_wf2_* program's.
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
    } else {
      if (err) *err = "CUDA path module has no luPtScene";
      freeScene();
      return false;
    }
  }
  // Path tracing without convergence checks takes several samples per launch
  // (RtSampleBatch, sized from the first launch's time), in the megakernel
  // or WF2 (not for splats or volumes).
  const bool wf2 = wf2Ready_ && wf2SceneBytes_ == sizeof(RtPathScene) && productionPath &&
                   StageKernel(cam) == pathKernel_ &&
                   !(pointCount_ < 0 && pointChunkCount_ > 0) && numVols_ == 0;
  const bool batched = productionPath && !adaptive && samples > 1;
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
    if (wf2) {
      if (!launchWf2(w, h, args, err)) { freeScene(); return false; }
    } else {
      // The curves (0) or the rays for the hardware (2), then the rest (1).
      // Then the shadow rays for the hardware (3).
      for (int step = 0; primary && step < 3; ++step) {
        const bool hardware = swept && swept_.active() && step != 1;
        // The layers end at the rest, which so comes first.
        const bool restFirst = sweptLayers && primaryRest_ && swept_.active();
        if (step == 1 && restFirst) continue;
        if (step == 2 && !(hardware && sweptShadows)) continue;
        void* k = primaryKernels_[step == 2 ? (sceneLean_ ? 4 : 3) : step ? 1 : (hardware ? 2 : 0)];
        if (k)
          CU_OK(cuLaunchKernel(reinterpret_cast<CUfunction>(k), gx, gy, 1, 8, 8, 1, 0,
                               reinterpret_cast<CUstream>(stream_), args, nullptr),
                "cuLaunchKernel(primary)");
        if (step == 0 && restFirst)
          CU_OK(cuLaunchKernel(reinterpret_cast<CUfunction>(primaryKernels_[1]), gx, gy, 1, 8, 8, 1, 0,
                               reinterpret_cast<CUstream>(stream_), args, nullptr),
                "cuLaunchKernel(primary rest)");
        if (!hardware) continue;
        CU_OK(cuStreamSynchronize(reinterpret_cast<CUstream>(stream_)), "cuStreamSynchronize(rays)");
        std::string why;
        if (swept_.trace(step == 2, &why)) continue;
        LOGW("CUDA --moving-curves: %s; CUDA traces the rays", why.c_str());
        if (!buildCurveTree(err) || !preparePrimary(w, h, true, 0, false, false, err)) return false;
        step = -1;  // from the start, without the hardware
      }
      const bool lean = primary && primaryKernels_[5] && renderMode == 0 &&
                        (!sceneTransmits_ || (sweptLayers && swept_.active())) &&
                        (!shadowLights_ || (sweptShadows && swept_.active() && !primaryRest_));
      CU_OK(cuLaunchKernel(reinterpret_cast<CUfunction>(lean ? primaryKernels_[5] : StageKernel(cam)), gx, gy, 1,
                           8, 8, 1, 0, reinterpret_cast<CUstream>(stream_), args, nullptr),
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
