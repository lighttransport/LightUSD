// SPDX-License-Identifier: Apache-2.0
// lusdview - Metal backend for the HIP/CUDA path-tracing kernel.
//
// Implements the hipew entry points (hipew.h) on Metal, so HipRayTracer's
// host code drives Apple GPUs unchanged:
//   - device memory = shared-storage MTLBuffers; a "device pointer" is the
//     buffer's gpuAddress (Metal 3), so pointer arithmetic on the host works and
//     the kernel receives plain `device T*` fields in its argument struct;
//   - hiprtc = MSL runtime compile of raytracer_kernel_src.txt behind a small
//     compatibility prelude (address spaces via LU_DEV/LU_TH, CUDA math names);
//   - hipModuleLaunchKernel = pack the void** args into the kernel's argument
//     struct (C layout, parsed from the trace() signature) and dispatch, waiting
//     for completion (every call is synchronous; streams are no-ops).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "hipew.h"
#include "gpu_scene.hh"  // kRtMaxSampleBatch (Cam size)

#if !__has_feature(objc_arc)
#error "metal_hip_shim.mm must be compiled with -fobjc-arc"
#endif

namespace {

std::mutex gMu;
id<MTLDevice> gDevice;
id<MTLCommandQueue> gQueue;
std::map<uint64_t, id<MTLBuffer>> gBuffers;  // gpuAddress -> buffer
std::string gLastError;

const char kPrelude[] = R"MSL(#include <metal_stdlib>
using namespace metal;
#define LU_DEV device
#define LU_TH thread
#define __device__
#define __forceinline__ inline
#define __noinline__ 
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
#define __float_as_uint(x) as_type<uint>(float(x))
#define __uint_as_float(x) as_type<float>(uint(x))
#define __int_as_float(x) as_type<float>(int(x))
#define __float_as_int(x) as_type<int>(float(x))
#define half lu_half_
)MSL";

struct Param {
  std::string decl, name;
  size_t size = 4, align = 4, offset = 0;
};

struct Program {
  std::string source, log;
  id<MTLComputePipelineState> pipeline;
};

struct Module {
  id<MTLComputePipelineState> pipeline;
  std::vector<Param> params;
  size_t argBytes = 0;
};

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
  return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// Turn the CUDA/HIP trace() entry into an inline function plus a Metal kernel
// that unpacks a constant argument struct. Returns false if not found.
// The kernel's by-value Cam (must match the host's in hip_raytracer.cc).
constexpr size_t kCamBytes = (68 + 2 * lusdview::kRtMaxSampleBatch) * sizeof(float);

bool TranslateKernel(const std::string& src, std::string* msl, std::vector<Param>* params,
                     size_t* argBytes, std::string* err) {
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
    Param p;
    p.decl = Trim(plist.substr(start, comma - start));
    for (char& c : p.decl) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
    size_t ne = p.decl.size();
    size_t nb = ne;
    while (nb > 0 && (std::isalnum(static_cast<unsigned char>(p.decl[nb - 1])) || p.decl[nb - 1] == '_')) --nb;
    p.name = p.decl.substr(nb);
    if (p.decl.find('*') != std::string::npos) { p.size = 8; p.align = 8; }
    else if (p.decl.compare(0, 4, "Cam ") == 0) { p.size = kCamBytes; p.align = 4; }
    else { p.size = 4; p.align = 4; }  // int / unsigned / float
    params->push_back(p);
    start = comma + 1;
  }
  size_t off = 0, maxAlign = 4;
  for (Param& p : *params) {
    off = (off + p.align - 1) / p.align * p.align;
    p.offset = off;
    off += p.size;
    if (p.align > maxAlign) maxAlign = p.align;
  }
  *argBytes = (off + maxAlign - 1) / maxAlign * maxAlign;

  std::string body = src.substr(0, at) +
      "inline void trace_impl(uint3 blockIdx, uint3 blockDim, uint3 threadIdx, " + plist +
      src.substr(close);
  std::string wrap = "\nstruct TraceArgs {\n";
  for (const Param& p : *params) wrap += "  " + p.decl + ";\n";
  wrap += "};\nstatic_assert(sizeof(Cam) == " + std::to_string(kCamBytes) +
          ", \"Cam layout\");\n";
  wrap += "static_assert(sizeof(TraceArgs) == " + std::to_string(*argBytes) + ", \"TraceArgs layout\");\n";
  wrap += "kernel void trace(constant TraceArgs& a [[buffer(0)]],\n"
          "    uint3 tg [[threadgroup_position_in_grid]],\n"
          "    uint3 tpg [[threads_per_threadgroup]],\n"
          "    uint3 tid [[thread_position_in_threadgroup]]) {\n  trace_impl(tg, tpg, tid";
  for (const Param& p : *params) wrap += ", a." + p.name;
  wrap += ");\n}\n";
  *msl = std::string(kPrelude) + body + wrap;
  return true;
}

std::map<id<MTLComputePipelineState>, Module*> gModules;

id<MTLBuffer> Find(uint64_t addr, size_t* offset) {
  auto it = gBuffers.upper_bound(addr);
  if (it == gBuffers.begin()) return nil;
  --it;
  if (addr - it->first >= it->second.length) return nil;
  *offset = static_cast<size_t>(addr - it->first);
  return it->second;
}

hipError_t Fail(const std::string& what) {
  gLastError = what;
  std::fprintf(stderr, "[metal] %s\n", what.c_str());
  return 1;
}

// --- HIP runtime --------------------------------------------------------------
hipError_t mInit(unsigned int) { return gDevice ? 0 : Fail("no Metal device"); }
hipError_t mDriverGetVersion(int* v) { *v = 3; return 0; }
hipError_t mGetDeviceCount(int* c) { *c = gDevice ? 1 : 0; return 0; }
hipError_t mSetDevice(int d) { return d == 0 ? 0 : Fail("Metal device index out of range"); }
hipError_t mDeviceGet(hipDevice_t* d, int i) { *d = i; return i == 0 ? 0 : 1; }
hipError_t mDeviceGetName(char* name, int len, hipDevice_t) {
  std::snprintf(name, len, "Metal: %s", gDevice.name.UTF8String);
  return 0;
}
hipError_t mMalloc(void** ptr, size_t size) {
  std::lock_guard<std::mutex> lock(gMu);
  id<MTLBuffer> b = [gDevice newBufferWithLength:(size ? size : 1)
                                         options:MTLResourceStorageModeShared |
                                                 MTLResourceHazardTrackingModeUntracked];
  if (!b) return Fail("MTLBuffer allocation failed (" + std::to_string(size) + " bytes)");
  gBuffers[b.gpuAddress] = b;
  *ptr = reinterpret_cast<void*>(b.gpuAddress);
  return 0;
}
hipError_t mFree(void* ptr) {
  std::lock_guard<std::mutex> lock(gMu);
  gBuffers.erase(reinterpret_cast<uint64_t>(ptr));
  return 0;
}
hipError_t mMemGetInfo(size_t* freeB, size_t* total) {
  const uint64_t t = gDevice.recommendedMaxWorkingSetSize;
  const uint64_t used = gDevice.currentAllocatedSize;
  *total = t;
  *freeB = used < t ? t - used : 0;
  return 0;
}
hipError_t Copy(void* dst, const void* src, size_t n, bool toDevice) {
  std::lock_guard<std::mutex> lock(gMu);
  size_t off = 0;
  const uint64_t addr = reinterpret_cast<uint64_t>(toDevice ? dst : src);
  id<MTLBuffer> b = Find(addr, &off);
  if (!b || off + n > b.length) return Fail("memcpy outside a Metal buffer");
  char* base = static_cast<char*>(b.contents) + off;
  if (toDevice) std::memcpy(base, src, n); else std::memcpy(dst, base, n);
  return 0;
}
hipError_t mMemcpyHtoD(hipDeviceptr_t dst, const void* src, size_t n) { return Copy(dst, src, n, true); }
hipError_t mMemcpyDtoH(void* dst, hipDeviceptr_t src, size_t n) { return Copy(dst, src, n, false); }
hipError_t mMemcpyDtoHAsync(void* dst, hipDeviceptr_t src, size_t n, hipStream_t) {
  return Copy(dst, src, n, false);
}
hipError_t mHostMalloc(void** p, size_t n, unsigned int) {
  *p = std::malloc(n ? n : 1);
  return *p ? 0 : Fail("host malloc failed");
}
hipError_t mHostFree(void* p) { std::free(p); return 0; }
hipError_t mStreamCreate(hipStream_t* s) { *s = reinterpret_cast<hipStream_t>(1); return 0; }
hipError_t mStreamDestroy(hipStream_t) { return 0; }
hipError_t mStreamSynchronize(hipStream_t) { return 0; }
hipError_t mDeviceSynchronize() { return 0; }
const char* mGetErrorString(hipError_t) { return gLastError.empty() ? "Metal error" : gLastError.c_str(); }

hipError_t mModuleLoadData(hipModule_t* module, const void* image) {
  Module* m = nullptr;
  std::memcpy(&m, image, sizeof(m));
  if (!m) return Fail("invalid Metal module image");
  *module = reinterpret_cast<hipModule_t>(m);
  return 0;
}
hipError_t mModuleUnload(hipModule_t module) {
  delete reinterpret_cast<Module*>(module);
  return 0;
}
hipError_t mModuleGetFunction(hipFunction_t* f, hipModule_t module, const char* name) {
  if (std::strcmp(name, "trace") != 0) return Fail(std::string("no Metal function ") + name);
  *f = reinterpret_cast<hipFunction_t>(module);
  return 0;
}
hipError_t mModuleLaunchKernel(hipFunction_t f, unsigned gx, unsigned gy, unsigned gz,
                               unsigned bx, unsigned by, unsigned bz, unsigned,
                               hipStream_t, void** args, void**) {
  Module* m = reinterpret_cast<Module*>(f);
  std::vector<uint8_t> packed(m->argBytes, 0);
  for (size_t i = 0; i < m->params.size(); ++i)
    std::memcpy(packed.data() + m->params[i].offset, args[i], m->params[i].size);
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:m->pipeline];
    [enc setBytes:packed.data() length:packed.size() atIndex:0];
    {
      std::lock_guard<std::mutex> lock(gMu);
      for (auto& kv : gBuffers)
        [enc useResource:kv.second usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    }
    [enc dispatchThreadgroups:MTLSizeMake(gx, gy, gz)
        threadsPerThreadgroup:MTLSizeMake(bx, by, bz)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusError)
      return Fail(std::string("Metal dispatch failed: ") +
                  (cb.error ? cb.error.localizedDescription.UTF8String : "error"));
  }
  return 0;
}

// --- hiprtc -> MSL --------------------------------------------------------------
hiprtcResult rCreateProgram(hiprtcProgram* prog, const char* src, const char*, int,
                            const char* const*, const char* const*) {
  Program* p = new Program();
  p->source = src;
  *prog = reinterpret_cast<hiprtcProgram>(p);
  return 0;
}
hiprtcResult rCompileProgram(hiprtcProgram prog, int numOptions, const char* const* options) {
  Program* p = reinterpret_cast<Program*>(prog);
  Module* m = new Module();
  std::string msl, err;
  if (!TranslateKernel(p->source, &msl, &m->params, &m->argBytes, &err)) {
    p->log = err; delete m; return 1;
  }
  if (const char* dump = std::getenv("LUSDVIEW_METAL_DUMP_MSL")) {
    if (FILE* fp = std::fopen(dump, "wb")) { std::fwrite(msl.data(), 1, msl.size(), fp); std::fclose(fp); }
  }
  @autoreleasepool {
    MTLCompileOptions* opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_0;
    opts.mathMode = std::getenv("LUSDVIEW_METAL_FAST_MATH") ? MTLMathModeFast : MTLMathModeSafe;
    // The host selects the kernel stage and data layouts with -DNAME[=VALUE]
    // options (-DLU_STAGE_*, -DLU_BVH_WIDE, ...); other hiprtc flags don't apply.
    NSMutableDictionary* macros = [NSMutableDictionary dictionary];
    for (int i = 0; i < numOptions; ++i) {
      if (!options || !options[i] || std::strncmp(options[i], "-D", 2) != 0) continue;
      const std::string d = options[i] + 2;
      const size_t eq = d.find('=');
      const std::string name = d.substr(0, eq);
      const std::string value = eq == std::string::npos ? "1" : d.substr(eq + 1);
      macros[@(name.c_str())] = @(value.c_str());
    }
    opts.preprocessorMacros = macros;
    NSError* e = nil;
    id<MTLLibrary> lib = [gDevice newLibraryWithSource:@(msl.c_str()) options:opts error:&e];
    if (!lib) {
      p->log = e ? e.localizedDescription.UTF8String : "MSL compile failed";
      delete m; return 1;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"trace"];
    m->pipeline = [gDevice newComputePipelineStateWithFunction:fn error:&e];
    if (!m->pipeline) {
      p->log = e ? e.localizedDescription.UTF8String : "pipeline creation failed";
      delete m; return 1;
    }
  }
  p->pipeline = m->pipeline;
  gModules[m->pipeline] = m;
  return 0;
}
hiprtcResult rGetCodeSize(hiprtcProgram prog, size_t* n) {
  *n = sizeof(Module*);
  return reinterpret_cast<Program*>(prog)->pipeline ? 0 : 1;
}
hiprtcResult rGetCode(hiprtcProgram prog, char* code) {
  Program* p = reinterpret_cast<Program*>(prog);
  auto it = gModules.find(p->pipeline);
  if (it == gModules.end()) return 1;
  Module* m = it->second;
  gModules.erase(it);  // ownership moves to the hipModule_t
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
  auto it = gModules.find(p->pipeline);
  if (it != gModules.end()) { delete it->second; gModules.erase(it); }
  delete p;
  *prog = nullptr;
  return 0;
}
const char* rGetErrorString(hiprtcResult) { return "Metal compile error"; }

}  // namespace

// Point the hipew entry points at the Metal implementation. Returns
// HIPEW_SUCCESS, or nonzero when no Metal 3 device is present.
extern "C" int LusdviewMetalHipShimInstall(unsigned int /*mask*/) {
  static int result = -1;
  if (result >= 0) return result;
  gDevice = MTLCreateSystemDefaultDevice();
  if (!gDevice || ![gDevice supportsFamily:MTLGPUFamilyMetal3]) {
    result = 1;
    return result;
  }
  gQueue = [gDevice newCommandQueue];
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
