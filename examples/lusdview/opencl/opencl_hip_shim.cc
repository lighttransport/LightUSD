// SPDX-License-Identifier: Apache-2.0
// lusdview - OpenCL backend for the HIP/CUDA path-tracing kernel.
//
// Implements the hipew entry points (hipew.h) on OpenCL 1.2+, so HipRayTracer's
// host code drives any OpenCL GPU (AMD/Intel/NVIDIA) with the same single-source
// kernel (raytracer_kernel_src.txt) that HIP, CUDA and Metal run:
//   - the OpenCL ICD loader is opened at runtime (no SDK needed to build);
//   - device memory = cl_mem buffers. A "device pointer" is a fake address
//     ((slot + 1) << 40) so the host's pointer arithmetic (material sub-range
//     updates) works; copies translate it back to (buffer, offset);
//   - hiprtc = clBuildProgram of the kernel behind an OpenCL compat prelude;
//     the CUDA entry wrapper becomes a __kernel with blockIdx/blockDim/threadIdx
//     rebuilt from the work-item functions;
//   - hipModuleLaunchKernel = clSetKernelArg per parameter (buffer bases map to
//     their cl_mem, 0 to a NULL buffer) + clEnqueueNDRangeKernel + clFinish.
// Selected at runtime by LUSDVIEW_RT_API=opencl (lusdview --opencl-rt).
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "hipew.h"
#include "gpu_scene.hh"  // kRtMaxSampleBatch (Cam size)

namespace {

// ---- Minimal OpenCL 1.2 API surface (loaded dynamically) --------------------
typedef int32_t cl_int;
typedef uint32_t cl_uint;
typedef uint64_t cl_ulong;
typedef uint64_t cl_bitfield;
typedef cl_bitfield cl_device_type;
typedef cl_bitfield cl_mem_flags;
typedef cl_bitfield cl_command_queue_properties;
typedef cl_uint cl_bool;
typedef cl_uint cl_device_info;
typedef cl_uint cl_platform_info;
typedef cl_uint cl_program_build_info;
typedef intptr_t cl_context_properties;
typedef struct _cl_platform_id* cl_platform_id;
typedef struct _cl_device_id* cl_device_id;
typedef struct _cl_context* cl_context;
typedef struct _cl_command_queue* cl_command_queue;
typedef struct _cl_mem* cl_mem;
typedef struct _cl_program* cl_program;
typedef struct _cl_kernel* cl_kernel;
typedef struct _cl_event* cl_event;

constexpr cl_int CL_SUCCESS = 0;
constexpr cl_bool CL_TRUE = 1;
constexpr cl_device_type CL_DEVICE_TYPE_GPU = 1 << 2;
constexpr cl_mem_flags CL_MEM_READ_WRITE = 1 << 0;
constexpr cl_device_info CL_DEVICE_NAME = 0x102B;
constexpr cl_device_info CL_DEVICE_GLOBAL_MEM_SIZE = 0x101F;
constexpr cl_device_info CL_DEVICE_OPENCL_C_VERSION = 0x103D;
constexpr cl_platform_info CL_PLATFORM_NAME = 0x0902;
constexpr cl_program_build_info CL_PROGRAM_BUILD_LOG = 0x1183;

#if defined(_WIN32)
#define CLAPI __stdcall
#else
#define CLAPI
#endif
typedef cl_int(CLAPI* tclGetPlatformIDs)(cl_uint, cl_platform_id*, cl_uint*);
typedef cl_int(CLAPI* tclGetPlatformInfo)(cl_platform_id, cl_platform_info, size_t, void*, size_t*);
typedef cl_int(CLAPI* tclGetDeviceIDs)(cl_platform_id, cl_device_type, cl_uint, cl_device_id*, cl_uint*);
typedef cl_int(CLAPI* tclGetDeviceInfo)(cl_device_id, cl_device_info, size_t, void*, size_t*);
typedef cl_context(CLAPI* tclCreateContext)(const cl_context_properties*, cl_uint, const cl_device_id*,
                                            void(CLAPI*)(const char*, const void*, size_t, void*),
                                            void*, cl_int*);
typedef cl_int(CLAPI* tclReleaseContext)(cl_context);
typedef cl_command_queue(CLAPI* tclCreateCommandQueue)(cl_context, cl_device_id,
                                                       cl_command_queue_properties, cl_int*);
typedef cl_int(CLAPI* tclReleaseCommandQueue)(cl_command_queue);
typedef cl_mem(CLAPI* tclCreateBuffer)(cl_context, cl_mem_flags, size_t, void*, cl_int*);
typedef cl_int(CLAPI* tclReleaseMemObject)(cl_mem);
typedef cl_int(CLAPI* tclEnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t,
                                             const void*, cl_uint, const cl_event*, cl_event*);
typedef cl_int(CLAPI* tclEnqueueReadBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, void*,
                                            cl_uint, const cl_event*, cl_event*);
typedef cl_program(CLAPI* tclCreateProgramWithSource)(cl_context, cl_uint, const char**, const size_t*,
                                                      cl_int*);
typedef cl_int(CLAPI* tclBuildProgram)(cl_program, cl_uint, const cl_device_id*, const char*,
                                       void(CLAPI*)(cl_program, void*), void*);
typedef cl_int(CLAPI* tclGetProgramBuildInfo)(cl_program, cl_device_id, cl_program_build_info, size_t,
                                              void*, size_t*);
typedef cl_int(CLAPI* tclReleaseProgram)(cl_program);
typedef cl_kernel(CLAPI* tclCreateKernel)(cl_program, const char*, cl_int*);
typedef cl_int(CLAPI* tclReleaseKernel)(cl_kernel);
typedef cl_int(CLAPI* tclSetKernelArg)(cl_kernel, cl_uint, size_t, const void*);
typedef cl_int(CLAPI* tclEnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t*,
                                               const size_t*, const size_t*, cl_uint, const cl_event*,
                                               cl_event*);
typedef cl_int(CLAPI* tclFinish)(cl_command_queue);

struct ClApi {
  tclGetPlatformIDs GetPlatformIDs;
  tclGetPlatformInfo GetPlatformInfo;
  tclGetDeviceIDs GetDeviceIDs;
  tclGetDeviceInfo GetDeviceInfo;
  tclCreateContext CreateContext;
  tclReleaseContext ReleaseContext;
  tclCreateCommandQueue CreateCommandQueue;
  tclReleaseCommandQueue ReleaseCommandQueue;
  tclCreateBuffer CreateBuffer;
  tclReleaseMemObject ReleaseMemObject;
  tclEnqueueWriteBuffer EnqueueWriteBuffer;
  tclEnqueueReadBuffer EnqueueReadBuffer;
  tclCreateProgramWithSource CreateProgramWithSource;
  tclBuildProgram BuildProgram;
  tclGetProgramBuildInfo GetProgramBuildInfo;
  tclReleaseProgram ReleaseProgram;
  tclCreateKernel CreateKernel;
  tclReleaseKernel ReleaseKernel;
  tclSetKernelArg SetKernelArg;
  tclEnqueueNDRangeKernel EnqueueNDRangeKernel;
  tclFinish Finish;
} cl;

bool LoadOpenCl(std::string* why) {
#if defined(_WIN32)
  HMODULE lib = LoadLibraryA("OpenCL.dll");
  auto sym = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(lib, n)); };
#else
  void* lib = dlopen("libOpenCL.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) lib = dlopen("libOpenCL.so", RTLD_NOW | RTLD_LOCAL);
#if defined(__APPLE__)
  if (!lib) lib = dlopen("/System/Library/Frameworks/OpenCL.framework/OpenCL", RTLD_NOW);
#endif
  auto sym = [&](const char* n) { return dlsym(lib, n); };
#endif
  if (!lib) { *why = "OpenCL ICD loader not found"; return false; }
#define LOAD(name)                                                        \
  cl.name = reinterpret_cast<tcl##name>(sym("cl" #name));                 \
  if (!cl.name) { *why = "OpenCL symbol missing: cl" #name; return false; }
  LOAD(GetPlatformIDs) LOAD(GetPlatformInfo) LOAD(GetDeviceIDs) LOAD(GetDeviceInfo)
  LOAD(CreateContext) LOAD(ReleaseContext) LOAD(CreateCommandQueue) LOAD(ReleaseCommandQueue)
  LOAD(CreateBuffer) LOAD(ReleaseMemObject) LOAD(EnqueueWriteBuffer) LOAD(EnqueueReadBuffer)
  LOAD(CreateProgramWithSource) LOAD(BuildProgram) LOAD(GetProgramBuildInfo) LOAD(ReleaseProgram)
  LOAD(CreateKernel) LOAD(ReleaseKernel) LOAD(SetKernelArg) LOAD(EnqueueNDRangeKernel) LOAD(Finish)
#undef LOAD
  return true;
}

// ---- State -------------------------------------------------------------------
struct Device { cl_platform_id platform; cl_device_id id; std::string name, clc, platformName; };
std::vector<Device> gDevices;
int gCurrent = -1;
cl_context gContext = nullptr;
cl_command_queue gQueue = nullptr;
std::mutex gMu;
struct Buffer { cl_mem mem; size_t size; };
std::map<uint64_t, Buffer> gBuffers;  // fake base -> buffer
uint64_t gNextSlot = 1;
std::string gLastError;
constexpr int kSlotShift = 40;

hipError_t Fail(const std::string& what) {
  gLastError = what;
  std::fprintf(stderr, "[opencl] %s\n", what.c_str());
  return 1;
}

bool Find(uint64_t addr, Buffer* b, size_t* offset) {
  auto it = gBuffers.upper_bound(addr);
  if (it == gBuffers.begin()) return false;
  --it;
  if (addr - it->first >= it->second.size) return false;
  *b = it->second;
  *offset = static_cast<size_t>(addr - it->first);
  return true;
}

const char kPrelude[] = R"CL(
#define LU_DEV __global
// Thread-local out-params/references. Explicit __private (as Metal's `thread`)
// rather than OpenCL 2.0 generic pointers: AMD's Windows OpenCL compiler
// (Ellesmere/RX 570) lost writes through generic pointers to private
// variables (rndf seed never advanced -> correlated samples).
#define LU_TH __private
#define __device__
#define __forceinline__ inline
#define __noinline__ __attribute__((noinline))
#define nullptr 0
#define static_assert(c, m)
#define half lu_half_
#define expf exp
#define exp2f exp2
#define logf log
#define log2f log2
#define log10f log10
#define fminf fmin
#define fmaxf fmax
#define fmaf fma
#define sqrtf sqrt
#define rsqrtf rsqrt
#define powf pow
#define fabsf fabs
#define floorf floor
#define ceilf ceil
#define roundf round
#define truncf trunc
#define fmodf fmod
#define cosf cos
#define sinf sin
#define tanf tan
#define acosf acos
#define asinf asin
#define atanf atan
#define atan2f atan2
#define sinhf sinh
#define coshf cosh
#define tanhf tanh
#define hypotf hypot
#define cbrtf cbrt
#define copysignf copysign
#define ldexpf ldexp
#define __float_as_uint(x) as_uint((float)(x))
#define __uint_as_float(x) as_float((uint)(x))
#define __int_as_float(x) as_float((int)(x))
#define __float_as_int(x) as_int((float)(x))
)CL";

enum class Kind { Pointer, Scalar4, Cam };
struct Param { Kind kind; size_t size; };
struct Module {
  cl_program program = nullptr;
  cl_kernel kernel = nullptr;
  std::vector<Param> params;
};
struct Program {
  std::string source, log;
  Module* module = nullptr;
};

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
  return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// The MSVC build loads the kernel from a Win32 resource holding the raw .txt,
// which still contains the `)CUDA" R"CUDA(` literal-chunk markers the C++
// compiler strips elsewhere; drop them.
std::string StripChunkMarkers(std::string s) {
  const std::string close = ")CUDA\"", open = "R\"CUDA(";
  for (size_t at = s.find(close); at != std::string::npos; at = s.find(close, at)) {
    const size_t next = s.find(open, at + close.size());
    if (next == std::string::npos) break;
    s.erase(at, next + open.size() - at);
  }
  return s;
}

bool Translate(const std::string& rawSrc, std::string* out, std::vector<Param>* params,
               std::string* err) {
  const std::string src = StripChunkMarkers(rawSrc);
  // `extern "C" __global__ void [LU_TRACE_ATTR] trace(<params>){`; the
  // attribute macro is CUDA/HIP-only and the parameter list may be the
  // LU_TRACE_KPARAMS macro, whose #define body is spliced in here.
  std::string key = "extern \"C\" __global__ void trace(";
  size_t at = src.find(key);
  if (at == std::string::npos) {
    key = "extern \"C\" __global__ void LU_TRACE_ATTR trace(";
    at = src.find(key);
  }
  if (at == std::string::npos) { *err = "trace() entry point not found"; return false; }
  const size_t open = at + key.size();
  const size_t close = src.find("){", open);
  if (close == std::string::npos) { *err = "trace() signature not terminated"; return false; }
  std::string plist = src.substr(open, close - open);
  if (Trim(plist) == "LU_TRACE_KPARAMS") {
    const std::string def = "#define LU_TRACE_KPARAMS ";
    const size_t d = src.find(def);
    if (d == std::string::npos) { *err = "LU_TRACE_KPARAMS definition not found"; return false; }
    plist.clear();
    for (size_t i = d + def.size(); i < src.size(); ++i) {
      if (src[i] == '\\' && i + 1 < src.size() && src[i + 1] == '\n') { ++i; continue; }
      if (src[i] == '\n') break;
      plist += src[i];
    }
  }
  params->clear();
  size_t start = 0;
  while (start <= plist.size()) {
    size_t comma = plist.find(',', start);
    if (comma == std::string::npos) comma = plist.size();
    const std::string decl = Trim(plist.substr(start, comma - start));
    if (decl.find('*') != std::string::npos) params->push_back({Kind::Pointer, sizeof(cl_mem)});
    else if (decl.compare(0, 4, "Cam ") == 0)  // must match the host/kernel Cam
      params->push_back({Kind::Cam, (68 + 2 * lusdview::kRtMaxSampleBatch) * sizeof(float)});
    else params->push_back({Kind::Scalar4, 4});
    start = comma + 1;
  }
  // OpenCL C needs `struct` tags unless typedef'd: forward-typedef every struct.
  std::string typedefs;
  for (size_t pos = 0; (pos = src.find("struct ", pos)) != std::string::npos; pos += 7) {
    size_t b = pos + 7, e = b;
    while (e < src.size() && (std::isalnum(static_cast<unsigned char>(src[e])) || src[e] == '_')) ++e;
    size_t brace = src.find_first_not_of(" \t\r\n", e);
    if (e > b && brace != std::string::npos && src[brace] == '{' &&
        (pos == 0 || src[pos - 1] == '\n' || src[pos - 1] == ' ' || src[pos - 1] == '\t')) {
      const std::string name = src.substr(b, e - b);
      const std::string line = "typedef struct " + name + " " + name + ";\n";
      if (typedefs.find(line) == std::string::npos) typedefs += line;
    }
  }
  *out = std::string(kPrelude) + typedefs + src.substr(0, at) + "__kernel void trace(" + plist +
         "){\n  // From get_global_id, which (unlike get_group_id) includes the global\n"
         "  // offset the host uses for tiled launches.\n"
         "  const uint3 blockIdx=(uint3)((uint)(get_global_id(0)/get_local_size(0)),"
         "(uint)(get_global_id(1)/get_local_size(1)),0u);\n"
         "  const uint3 blockDim=(uint3)((uint)get_local_size(0),(uint)get_local_size(1),1u);\n"
         "  const uint3 threadIdx=(uint3)((uint)get_local_id(0),(uint)get_local_id(1),0u);\n" +
         src.substr(close + 2);
  return true;
}

// ---- HIP runtime -------------------------------------------------------------
void Enumerate() {
  if (!gDevices.empty()) return;
  cl_uint np = 0;
  if (cl.GetPlatformIDs(0, nullptr, &np) != CL_SUCCESS || np == 0) return;
  std::vector<cl_platform_id> plats(np);
  cl.GetPlatformIDs(np, plats.data(), nullptr);
  for (cl_platform_id p : plats) {
    cl_uint nd = 0;
    if (cl.GetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 0, nullptr, &nd) != CL_SUCCESS || nd == 0) continue;
    char pname[256] = {};
    cl.GetPlatformInfo(p, CL_PLATFORM_NAME, sizeof(pname) - 1, pname, nullptr);
    std::vector<cl_device_id> devs(nd);
    cl.GetDeviceIDs(p, CL_DEVICE_TYPE_GPU, nd, devs.data(), nullptr);
    for (cl_device_id d : devs) {
      char name[256] = {}, clc[128] = {};
      cl.GetDeviceInfo(d, CL_DEVICE_NAME, sizeof(name) - 1, name, nullptr);
      cl.GetDeviceInfo(d, CL_DEVICE_OPENCL_C_VERSION, sizeof(clc) - 1, clc, nullptr);
      gDevices.push_back({p, d, name, clc, pname});
    }
  }
}
hipError_t mInit(unsigned int) {
  Enumerate();
  return gDevices.empty() ? Fail("no OpenCL GPU device") : 0;
}
hipError_t mDriverGetVersion(int* v) { *v = 120; return 0; }
hipError_t mGetDeviceCount(int* c) { Enumerate(); *c = static_cast<int>(gDevices.size()); return 0; }
hipError_t mSetDevice(int d) {
  std::lock_guard<std::mutex> lock(gMu);
  Enumerate();
  if (d < 0 || d >= static_cast<int>(gDevices.size())) return Fail("OpenCL device index out of range");
  if (d == gCurrent && gContext) return 0;
  if (!gBuffers.empty() && gContext) return Fail("cannot switch OpenCL device with live buffers");
  if (gQueue) cl.ReleaseCommandQueue(gQueue);
  if (gContext) cl.ReleaseContext(gContext);
  gQueue = nullptr; gContext = nullptr;
  cl_int e = 0;
  gContext = cl.CreateContext(nullptr, 1, &gDevices[d].id, nullptr, nullptr, &e);
  if (!gContext || e != CL_SUCCESS) return Fail("clCreateContext failed: " + std::to_string(e));
  gQueue = cl.CreateCommandQueue(gContext, gDevices[d].id, 0, &e);
  if (!gQueue || e != CL_SUCCESS) return Fail("clCreateCommandQueue failed: " + std::to_string(e));
  gCurrent = d;
  return 0;
}
hipError_t mDeviceGet(hipDevice_t* d, int i) { *d = i; return 0; }
hipError_t mDeviceGetName(char* name, int len, hipDevice_t d) {
  Enumerate();
  if (d < 0 || d >= static_cast<int>(gDevices.size())) return 1;
  std::snprintf(name, len, "OpenCL: %s", gDevices[d].name.c_str());
  return 0;
}
hipError_t mMalloc(void** ptr, size_t size) {
  std::lock_guard<std::mutex> lock(gMu);
  if (!gContext) return Fail("OpenCL context not created");
  cl_int e = 0;
  const size_t bytes = size ? size : 4;
  cl_mem m = cl.CreateBuffer(gContext, CL_MEM_READ_WRITE, bytes, nullptr, &e);
  if (!m || e != CL_SUCCESS)
    return Fail("clCreateBuffer(" + std::to_string(size) + ") failed: " + std::to_string(e));
  const uint64_t base = (gNextSlot++) << kSlotShift;
  gBuffers[base] = {m, bytes};
  *ptr = reinterpret_cast<void*>(base);
  return 0;
}
hipError_t mFree(void* ptr) {
  std::lock_guard<std::mutex> lock(gMu);
  auto it = gBuffers.find(reinterpret_cast<uint64_t>(ptr));
  if (it == gBuffers.end()) return 0;
  cl.ReleaseMemObject(it->second.mem);
  gBuffers.erase(it);
  return 0;
}
hipError_t mMemGetInfo(size_t* freeB, size_t* total) {
  cl_ulong t = 0;
  if (gCurrent >= 0) cl.GetDeviceInfo(gDevices[gCurrent].id, CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(t), &t, nullptr);
  size_t used = 0;
  for (auto& kv : gBuffers) used += kv.second.size;
  *total = static_cast<size_t>(t);
  *freeB = used < t ? static_cast<size_t>(t - used) : 0;
  return 0;
}
hipError_t Copy(void* host, uint64_t addr, size_t n, bool toDevice) {
  std::lock_guard<std::mutex> lock(gMu);
  Buffer b{}; size_t off = 0;
  if (!Find(addr, &b, &off) || off + n > b.size) return Fail("copy outside an OpenCL buffer");
  if (n == 0) return 0;
  const cl_int e = toDevice
      ? cl.EnqueueWriteBuffer(gQueue, b.mem, CL_TRUE, off, n, host, 0, nullptr, nullptr)
      : cl.EnqueueReadBuffer(gQueue, b.mem, CL_TRUE, off, n, host, 0, nullptr, nullptr);
  return e == CL_SUCCESS ? 0 : Fail("OpenCL buffer copy failed: " + std::to_string(e));
}
hipError_t mMemcpyHtoD(hipDeviceptr_t dst, const void* src, size_t n) {
  return Copy(const_cast<void*>(src), reinterpret_cast<uint64_t>(dst), n, true);
}
hipError_t mMemcpyDtoH(void* dst, hipDeviceptr_t src, size_t n) {
  return Copy(dst, reinterpret_cast<uint64_t>(src), n, false);
}
hipError_t mMemcpyDtoHAsync(void* dst, hipDeviceptr_t src, size_t n, hipStream_t) {
  return Copy(dst, reinterpret_cast<uint64_t>(src), n, false);
}
hipError_t mHostMalloc(void** p, size_t n, unsigned int) {
  *p = std::malloc(n ? n : 1);
  return *p ? 0 : Fail("host malloc failed");
}
hipError_t mHostFree(void* p) { std::free(p); return 0; }
hipError_t mStreamCreate(hipStream_t* s) { *s = reinterpret_cast<hipStream_t>(1); return 0; }
hipError_t mStreamDestroy(hipStream_t) { return 0; }
hipError_t mStreamSynchronize(hipStream_t) { return gQueue && cl.Finish(gQueue) != CL_SUCCESS ? 1 : 0; }
hipError_t mDeviceSynchronize() { return gQueue && cl.Finish(gQueue) != CL_SUCCESS ? 1 : 0; }
const char* mGetErrorString(hipError_t) { return gLastError.empty() ? "OpenCL error" : gLastError.c_str(); }

hipError_t mModuleLoadData(hipModule_t* module, const void* image) {
  Module* m = nullptr;
  std::memcpy(&m, image, sizeof(m));
  if (!m) return Fail("invalid OpenCL module image");
  *module = reinterpret_cast<hipModule_t>(m);
  return 0;
}
hipError_t mModuleUnload(hipModule_t module) {
  Module* m = reinterpret_cast<Module*>(module);
  if (!m) return 0;
  if (m->kernel) cl.ReleaseKernel(m->kernel);
  if (m->program) cl.ReleaseProgram(m->program);
  delete m;
  return 0;
}
hipError_t mModuleGetFunction(hipFunction_t* f, hipModule_t module, const char* name) {
  if (std::strcmp(name, "trace") != 0) return Fail(std::string("no OpenCL kernel ") + name);
  *f = reinterpret_cast<hipFunction_t>(module);
  return 0;
}
hipError_t mModuleLaunchKernel(hipFunction_t f, unsigned gx, unsigned gy, unsigned gz,
                               unsigned bx, unsigned by, unsigned bz, unsigned,
                               hipStream_t, void** args, void**) {
  Module* m = reinterpret_cast<Module*>(f);
  std::lock_guard<std::mutex> lock(gMu);
  for (size_t i = 0; i < m->params.size(); ++i) {
    const Param& p = m->params[i];
    cl_int e = CL_SUCCESS;
    if (p.kind == Kind::Pointer) {
      uint64_t addr = 0;
      std::memcpy(&addr, args[i], sizeof(addr));
      cl_mem mem = nullptr;
      if (addr) {
        auto it = gBuffers.find(addr);
        if (it == gBuffers.end())
          return Fail("kernel argument " + std::to_string(i) + " is not an OpenCL buffer base");
        mem = it->second.mem;
      }
      e = cl.SetKernelArg(m->kernel, static_cast<cl_uint>(i), sizeof(cl_mem), &mem);
    } else {
      e = cl.SetKernelArg(m->kernel, static_cast<cl_uint>(i), p.size, args[i]);
    }
    if (e != CL_SUCCESS)
      return Fail("clSetKernelArg(" + std::to_string(i) + ") failed: " + std::to_string(e));
  }
  // Launch in tiles of at most kTile x kTile work-items (LUSDVIEW_OPENCL_TILE).
  // AMD's Windows driver silently skipped whole-frame launches of the
  // subsurface-heavy kernel at 256x256 (black image, no error), presumably
  // the per-item private/scratch memory of 65k concurrent items; tiles also
  // keep each submit short for the Windows GPU watchdog (TDR).
  (void)gz; (void)bz;
  size_t tile = 128;
  if (const char* t = std::getenv("LUSDVIEW_OPENCL_TILE")) tile = std::strtoul(t, nullptr, 10);
  const size_t gw = size_t(gx) * bx, gh = size_t(gy) * by;
  const size_t tw = tile ? (std::max<size_t>)(bx, tile / bx * bx) : gw;
  const size_t th = tile ? (std::max<size_t>)(by, tile / by * by) : gh;
  const size_t local[2] = {bx, by};
  for (size_t y = 0; y < gh; y += th) {
    for (size_t x = 0; x < gw; x += tw) {
      const size_t offset[2] = {x, y};
      const size_t global[2] = {(std::min)(tw, gw - x), (std::min)(th, gh - y)};
      cl_int e = cl.EnqueueNDRangeKernel(gQueue, m->kernel, 2, offset, global, local, 0, nullptr,
                                         nullptr);
      if (e != CL_SUCCESS) return Fail("clEnqueueNDRangeKernel failed: " + std::to_string(e));
      e = cl.Finish(gQueue);
      if (e != CL_SUCCESS) return Fail("clFinish failed: " + std::to_string(e));
    }
  }
  return 0;
}

// ---- hiprtc -> OpenCL C ---------------------------------------------------------
hiprtcResult rCreateProgram(hiprtcProgram* prog, const char* src, const char*, int,
                            const char* const*, const char* const*) {
  Program* p = new Program();
  p->source = src;
  *prog = reinterpret_cast<hiprtcProgram>(p);
  return 0;
}
hiprtcResult rCompileProgram(hiprtcProgram prog, int numOptions, const char* const* options) {
  Program* p = reinterpret_cast<Program*>(prog);
  // The host selects the kernel stage and data layouts (-DLU_STAGE_*,
  // -DLU_BVH_WIDE, -DLU_GRAPH_SLOTTED, ...) with -D options; OpenCL takes
  // them verbatim. Other hiprtc flags (-ffast-math, -O3) don't apply.
  std::string defines;
  for (int i = 0; i < numOptions; ++i)
    if (options && options[i] && std::strncmp(options[i], "-D", 2) == 0)
      defines += std::string(" ") + options[i];
  if (!gContext || gCurrent < 0) { p->log = "OpenCL device not selected"; return 1; }
  Module* m = new Module();
  std::string cl_src, err;
  if (!Translate(p->source, &cl_src, &m->params, &err)) { p->log = err; delete m; return 1; }
  if (const char* dump = std::getenv("LUSDVIEW_OPENCL_DUMP_SOURCE")) {
    if (FILE* fp = std::fopen(dump, "wb")) { std::fwrite(cl_src.data(), 1, cl_src.size(), fp); std::fclose(fp); }
  }
  cl_int e = 0;
  const char* text = cl_src.c_str();
  const size_t len = cl_src.size();
  m->program = cl.CreateProgramWithSource(gContext, 1, &text, &len, &e);
  if (!m->program || e != CL_SUCCESS) { p->log = "clCreateProgramWithSource failed"; delete m; return 1; }
  // OpenCL C 2.0 when offered (generic address space for private/global
  // pointer helpers); 1.2 otherwise. ROCm's OpenCL compiler (LLVM 24, gfx1201)
  // segfaults in the inliner (isSelectWithIdenticalPHI) on this kernel at any
  // -O level, so AMD platforms outside Windows build with -cl-opt-disable
  // (LUSDVIEW_OPENCL_OPTIMIZE=1/0 forces it either way). AMD's Windows OpenCL
  // compiler (RX 570) is fine optimised and ~2x faster.
  // LUSDVIEW_OPENCL_OPTIONS replaces the options.
  const Device& dev = gDevices[gCurrent];
  std::string opts = dev.clc.find("OpenCL C 2") != std::string::npos ||
                             dev.clc.find("OpenCL C 3") != std::string::npos
                         ? "-cl-std=CL2.0" : "-cl-std=CL1.2";
  const char* optimize = std::getenv("LUSDVIEW_OPENCL_OPTIMIZE");
#if defined(_WIN32)
  bool disableOpt = false;
#else
  bool disableOpt = dev.platformName.find("AMD") != std::string::npos;
#endif
  if (optimize && optimize[0]) disableOpt = optimize[0] == '0';
  if (disableOpt) opts += " -cl-opt-disable";
  if (const char* o = std::getenv("LUSDVIEW_OPENCL_OPTIONS")) opts = o;
  opts += defines;
  std::fprintf(stderr, "[opencl] building trace for %s (%s) with \"%s\"\n", dev.name.c_str(),
               dev.platformName.c_str(), opts.c_str());
  e = cl.BuildProgram(m->program, 1, &dev.id, opts.c_str(), nullptr, nullptr);
  size_t logSize = 0;
  cl.GetProgramBuildInfo(m->program, dev.id, CL_PROGRAM_BUILD_LOG, 0, nullptr, &logSize);
  std::string log(logSize, '\0');
  if (logSize) cl.GetProgramBuildInfo(m->program, dev.id, CL_PROGRAM_BUILD_LOG, logSize, &log[0], nullptr);
  p->log = log;
  if (e != CL_SUCCESS) {
    p->log = "clBuildProgram (" + opts + ") failed: " + std::to_string(e) + "\n" + log;
    cl.ReleaseProgram(m->program);
    delete m;
    return 1;
  }
  m->kernel = cl.CreateKernel(m->program, "trace", &e);
  if (!m->kernel || e != CL_SUCCESS) {
    p->log = "clCreateKernel(trace) failed: " + std::to_string(e);
    cl.ReleaseProgram(m->program);
    delete m;
    return 1;
  }
  p->module = m;
  return 0;
}
hiprtcResult rGetCodeSize(hiprtcProgram prog, size_t* n) {
  *n = sizeof(Module*);
  return reinterpret_cast<Program*>(prog)->module ? 0 : 1;
}
hiprtcResult rGetCode(hiprtcProgram prog, char* code) {
  Program* p = reinterpret_cast<Program*>(prog);
  if (!p->module) return 1;
  Module* m = p->module;
  p->module = nullptr;  // ownership moves to the hipModule_t
  std::memcpy(code, &m, sizeof(m));
  return 0;
}
hiprtcResult rGetProgramLogSize(hiprtcProgram prog, size_t* n) {
  *n = reinterpret_cast<Program*>(prog)->log.size() + 1;
  return 0;
}
hiprtcResult rGetProgramLog(hiprtcProgram prog, char* log) {
  const std::string& l = reinterpret_cast<Program*>(prog)->log;
  std::memcpy(log, l.c_str(), l.size() + 1);
  return 0;
}
hiprtcResult rDestroyProgram(hiprtcProgram* prog) {
  Program* p = reinterpret_cast<Program*>(*prog);
  if (p && p->module) mModuleUnload(reinterpret_cast<hipModule_t>(p->module));
  delete p;
  *prog = nullptr;
  return 0;
}
const char* rGetErrorString(hiprtcResult) { return "OpenCL build error"; }

}  // namespace

// Point the hipew entry points at the OpenCL implementation. Returns
// HIPEW_SUCCESS, or nonzero when no OpenCL GPU is available.
extern "C" int LusdviewOpenClHipShimInstall(unsigned int /*mask*/) {
  static int result = -1;
  if (result >= 0) return result;
  std::string why;
  if (!LoadOpenCl(&why)) {
    std::fprintf(stderr, "[opencl] %s\n", why.c_str());
    result = 1;
    return result;
  }
  Enumerate();
  if (gDevices.empty()) {
    std::fprintf(stderr, "[opencl] no OpenCL GPU device\n");
    result = 1;
    return result;
  }
  hipew_hipInit = mInit;
  hipew_hipDriverGetVersion = mDriverGetVersion;
  hipew_hipGetDeviceCount = mGetDeviceCount;
  hipew_hipSetDevice = mSetDevice;
  hipew_hipDeviceGet = mDeviceGet;
  hipew_hipDeviceGetName = mDeviceGetName;
  hipew_hipMalloc = mMalloc;
  hipew_hipFree = mFree;
  hipew_hipMemGetInfo = mMemGetInfo;
  hipew_hipMemcpyHtoD = mMemcpyHtoD;
  hipew_hipMemcpyDtoH = mMemcpyDtoH;
  hipew_hipMemcpyDtoHAsync = mMemcpyDtoHAsync;
  hipew_hipHostMalloc = mHostMalloc;
  hipew_hipHostFree = mHostFree;
  hipew_hipStreamCreate = mStreamCreate;
  hipew_hipStreamDestroy = mStreamDestroy;
  hipew_hipStreamSynchronize = mStreamSynchronize;
  hipew_hipModuleLoadData = mModuleLoadData;
  hipew_hipModuleUnload = mModuleUnload;
  hipew_hipModuleGetFunction = mModuleGetFunction;
  hipew_hipModuleLaunchKernel = mModuleLaunchKernel;
  hipew_hipDeviceSynchronize = mDeviceSynchronize;
  hipew_hipGetErrorString = mGetErrorString;
  hipew_hiprtcCreateProgram = rCreateProgram;
  hipew_hiprtcCompileProgram = rCompileProgram;
  hipew_hiprtcGetCodeSize = rGetCodeSize;
  hipew_hiprtcGetCode = rGetCode;
  hipew_hiprtcGetProgramLogSize = rGetProgramLogSize;
  hipew_hiprtcGetProgramLog = rGetProgramLog;
  hipew_hiprtcDestroyProgram = rDestroyProgram;
  hipew_hiprtcGetErrorString = rGetErrorString;
  result = HIPEW_SUCCESS;
  return result;
}
