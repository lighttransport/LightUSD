// SPDX-License-Identifier: Apache-2.0
#include "cuda/cuda_moving_curves.hh"

#include <cstdint>
#include <cstring>
#include <vector>

#include "cuew.h"
#include "lightrt_c_cuda_curves_build.h"
#include "log.hh"

#if !defined(_MSC_VER)
#include "moving_curves_kernel.inc"  // kCurvesRlcHdr, kCurvesTraceHdr, kCurvesBuildHdr
#else
static const char* const kCurvesRlcHdr = "";
static const char* const kCurvesTraceHdr = "";
static const char* const kCurvesBuildHdr = "";
#endif

namespace lusdview {
namespace {

const char* kHeaderText[3] = {kCurvesRlcHdr, kCurvesTraceHdr, kCurvesBuildHdr};
const char* kHeaderName[3] = {"lightrt_c_cuda_rlc.h", "lightrt_c_cuda_curves_trace.h",
                                    "lightrt_c_cuda_curves_build.h"};

bool Check(CUresult r, const char* what, std::string* err) {
  if (r == CUDA_SUCCESS) return true;
  const char* s = nullptr;
  if (cuGetErrorString) cuGetErrorString(r, &s);
  if (err) *err = std::string("CUDA moving curves, ") + what + ": " + (s ? s : "error");
  return false;
}

struct Launcher {
  CUfunction* kernels;
  CUstream stream;
  CUresult result{CUDA_SUCCESS};
  bool operator()(int kernel, uint32_t blocks, uint32_t threads, void** args) {
    result = cuLaunchKernel(kernels[kernel], blocks, 1, 1, threads, 1, 1, 0, stream, args, nullptr);
    return result == CUDA_SUCCESS;
  }
};

CUdeviceptr Dev(void* p) { return static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(p)); }

}  // namespace

struct CudaMovingCurves::Impl {
  CUmodule module{nullptr};
  CUfunction kernels[CV_KERNELS]{};
  CUstream stream{nullptr};
  lrt_cv_build build{};
  void* staging{nullptr};
  size_t bytes{0};
  bool ready{false};
  bool built{false};  // the tree is that of the pose
  bool still{false}, shared{false};

  bool compile(int arch, std::string* err) {
    if (module) return true;
    static const char kSource[] =
        "typedef unsigned char uint8_t;\ntypedef unsigned int uint32_t;\n"
        "typedef unsigned long long uint64_t;\n#include \"lightrt_c_cuda_curves_build.h\"\n";
    nvrtcProgram prog = nullptr;
    if (nvrtcCreateProgram(&prog, kSource, "moving_curves.cu", 3, kHeaderText, kHeaderName) != NVRTC_SUCCESS) {
      if (err) *err = "CUDA moving curves: nvrtcCreateProgram failed";
      return false;
    }
    const std::string target = "--gpu-architecture=compute_" + std::to_string(arch);
    const char* opts[] = {target.c_str()};
    const bool ok = nvrtcCompileProgram(prog, 1, opts) == NVRTC_SUCCESS;
    std::string text;
    size_t size = 0;
    if (ok) nvrtcGetPTXSize(prog, &size); else nvrtcGetProgramLogSize(prog, &size);
    text.assign(size + 1, '\0');
    if (size) { if (ok) nvrtcGetPTX(prog, &text[0]); else nvrtcGetProgramLog(prog, &text[0]); }
    nvrtcDestroyProgram(&prog);
    if (!ok) {
      if (err) *err = std::string("CUDA moving curves: ") + text.c_str();
      return false;
    }
    if (!Check(cuModuleLoadData(&module, text.data()), "module", err)) { module = nullptr; return false; }
    static const char* const names[CV_KERNELS] = {LRT_CV_KERNEL_NAMES};
    for (int k = 0; k < CV_KERNELS; ++k)
      if (!Check(cuModuleGetFunction(&kernels[k], module, names[k]), names[k], err)) {
        cuModuleUnload(module);
        module = nullptr;
        return false;
      }
    return true;
  }

  bool alloc(void** to, size_t size, std::string* err) {
    CUdeviceptr p = 0;
    if (!Check(cuMemAlloc(&p, size), "allocation", err)) return false;
    *to = reinterpret_cast<void*>(static_cast<uintptr_t>(p));
    bytes += size;
    return true;
  }

  // The points and segment indices, that shading needs; the tree is the rest.
  bool shading(void** p) const { return p == &build.v.pts || p == &build.segs; }
  bool allocate(bool tree, std::string* err) {
    void** to[LRT_CV_BUFFERS];
    size_t size[LRT_CV_BUFFERS];
    lrt_cv_plan(&build, build.v.npts, build.nsegs, to, size);
    for (int i = 0; i < LRT_CV_BUFFERS; ++i)
      if (shading(to[i]) != tree && !*to[i] && !alloc(to[i], size[i], err)) return false;
    return true;
  }
  void release(void** p, size_t size) {
    if (!*p) return;
    cuMemFree(Dev(*p));
    *p = nullptr;
    bytes -= size;
  }
  // What only builds need.
  void freeScratch() {
    void** to[LRT_CV_BUFFERS];
    size_t size[LRT_CV_BUFFERS];
    lrt_cv_plan(&build, build.v.npts, build.nsegs, to, size);
    for (int i = 0; i < LRT_CV_BUFFERS; ++i)
      if (!shading(to[i]) && to[i] != &build.v.nodes && to[i] != &build.v.leaves) release(to[i], size[i]);
  }

  void free() {
    if (shared) build.v.pts = build.segs = nullptr;
    shared = false;
    void** to[LRT_CV_BUFFERS];
    size_t size[LRT_CV_BUFFERS];
    lrt_cv_plan(&build, 0, 0, to, size);
    for (void** p : to) if (*p) cuMemFree(Dev(*p));
    if (build.v.start) cuMemFree(Dev(build.v.start));
    if (build.v.rank) cuMemFree(Dev(build.v.rank));
    if (staging) cuMemFreeHost(staging);
    staging = nullptr;
    build = lrt_cv_build{};
    bytes = 0;
    ready = built = false;
  }
};

CudaMovingCurves::CudaMovingCurves() : impl_(new Impl()) {}
CudaMovingCurves::~CudaMovingCurves() = default;  // the owner destroys while its context lives

bool CudaMovingCurves::create(const MovingCurveLayout& layout, int compileArch, void* stream,
                              std::string* err) {
  Impl& m = *impl_;
  m.free();
  if (layout.segmentCount < 2 || !m.compile(compileArch, err)) return false;
  m.stream = reinterpret_cast<CUstream>(stream);
  m.still = layout.still;
  m.build.v.npts = layout.pointCount;
  m.build.nsegs = layout.segmentCount;
  bool ok = m.allocate(false, err);
  const size_t startBytes = layout.startBits.size() * 4, rankBytes = layout.ranks.size() * 4;
  ok = ok && m.alloc(&m.build.v.start, startBytes, err) && m.alloc(&m.build.v.rank, rankBytes, err) &&
       Check(cuMemcpyHtoD(Dev(m.build.v.start), layout.startBits.data(), startBytes), "upload", err) &&
       Check(cuMemcpyHtoD(Dev(m.build.v.rank), layout.ranks.data(), rankBytes), "upload", err);
  ok = ok && Check(cuMemAllocHost(&m.staging, size_t(layout.pointCount) * 16), "host allocation", err);
  m.build.v.root = 0;
  if (ok) {
    Launcher launch{m.kernels, m.stream};
    ok = lrt_cv_launch_segments(m.build, launch) || Check(launch.result, "segments", err);
  }
  m.ready = ok;
  if (!ok) m.free();
  return ok;
}

float* CudaMovingCurves::staging() const { return static_cast<float*>(impl_->staging); }

bool CudaMovingCurves::pose(std::string* err) {
  Impl& m = *impl_;
  m.built = false;
  if (!m.ready || !m.staging) {
    if (err) *err = "CUDA moving curves: no scene";
    return false;
  }
  return Check(cuMemcpyHtoDAsync(Dev(m.build.v.pts), m.staging, size_t(m.build.v.npts) * 16, m.stream),
               "point upload", err) &&
         Check(cuStreamSynchronize(m.stream), "point upload", err);
}

bool CudaMovingCurves::tree(std::string* err) {
  Impl& m = *impl_;
  if (m.ready && m.built) return true;
  if (!m.ready) {
    if (err) *err = "CUDA moving curves: no scene";
    return false;
  }
  if (!m.allocate(true, err)) {
    m.freeScratch();
    return false;
  }
  Launcher launch{m.kernels, m.stream};
  const int sorted = lrt_cv_launch_sort(m.build, launch);
  if (sorted < 0) return Check(launch.result, "sort", err);
  for (const bool byArea : {true, false}) {
    lrt_cv_counts got;
    if (!Check(cuMemsetD32Async(Dev(m.build.counts), 0, sizeof(got) / 4, m.stream), "reset", err)) return false;
    if (!lrt_cv_launch_tree(m.build, sorted, byArea, launch)) return Check(launch.result, "tree", err);
    if (!Check(cuStreamSynchronize(m.stream), "build", err) ||
        !Check(cuMemcpyDtoH(&got, Dev(m.build.counts), sizeof(got)), "readback", err))
      return false;
    if (!lrt_cv_tree_ok(m.build, got)) continue;
    if (m.still) m.freeScratch();
    return m.built = true;
  }
  if (err) *err = "CUDA moving curves: the tree does not fit";
  m.ready = false;
  return false;
}

void CudaMovingCurves::share(uint64_t points, uint64_t segments) {
  Impl& m = *impl_;
  if (!m.shared) {
    m.release(&m.build.v.pts, size_t(m.build.v.npts) * 16);
    m.release(&m.build.segs, size_t(m.build.nsegs) * 4);
  }
  m.shared = true;
  m.build.v.pts = reinterpret_cast<void*>(static_cast<uintptr_t>(points));
  m.build.segs = reinterpret_cast<void*>(static_cast<uintptr_t>(segments));
}
void CudaMovingCurves::releaseStaging() {
  if (impl_->staging) cuMemFreeHost(impl_->staging);
  impl_->staging = nullptr;
}
void CudaMovingCurves::destroy() { impl_->free(); }
void CudaMovingCurves::releaseProgram() {
  impl_->free();
  if (impl_->module) cuModuleUnload(impl_->module);
  impl_->module = nullptr;
}
void CudaMovingCurves::setClip(uint64_t values, float lo, float hi) {
  impl_->build.v.clip = reinterpret_cast<void*>(static_cast<uintptr_t>(values));
  impl_->build.v.clip_lo = lo;
  impl_->build.v.clip_hi = hi;
}
bool CudaMovingCurves::active() const { return impl_->ready; }
size_t CudaMovingCurves::deviceBytes() const { return impl_->bytes; }
const void* CudaMovingCurves::view(size_t* bytes) const {
  *bytes = sizeof(impl_->build.v);
  return &impl_->build.v;
}
uint64_t CudaMovingCurves::segments() const { return Dev(impl_->build.segs); }
uint64_t CudaMovingCurves::points() const { return Dev(impl_->build.v.pts); }
const char* const* CudaMovingCurves::headers() { return kHeaderText; }
const char* const* CudaMovingCurves::headerNames() { return kHeaderName; }

}  // namespace lusdview
