// SPDX-License-Identifier: Apache-2.0
// lusdview --moving-curves on CUDA: the points of all moving carriers on the
// device, and a tree over them that is built there for a pose once rays need it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "moving_curves.hh"

namespace lusdview {

class CudaMovingCurves {
 public:
  CudaMovingCurves();
  ~CudaMovingCurves();

  // All calls need the tracer's context to be current.
  // Compiles the build kernels (once) and allocates what shading needs.
  bool create(const MovingCurveLayout& layout, int compileArch, void* stream, std::string* err);
  // Page-locked memory for a pose, layout.pointCount * 4 floats: the device
  // copies straight from it. Null before create().
  float* staging() const;
  // Uploads the pose in staging(). Waits for it.
  bool pose(std::string* err);
  // Builds the pose's tree unless it is there; allocates it at first. Waits for it. Shading needs only
  // the points; rays need the tree.
  bool tree(std::string* err);
  // Uses these device buffers of another owner, with the same points and segments,
  // in place of its own. They must outlive the scene here.
  void share(uint64_t points, uint64_t segments);
  void releaseStaging();  // no other pose will come
  void destroy();         // the scene's buffers
  void releaseProgram();  // before the context goes away

  // Rays see only the parts of the curves whose value (4 bytes per point, on the
  // device) lies in [lo, hi]. values 0: everything.
  void setClip(uint64_t values, float lo, float hi);

  bool active() const;
  size_t deviceBytes() const;
  // The kernel globals luCv (cv_view) and luCvSegs.
  const void* view(size_t* bytes) const;
  uint64_t segments() const;
  uint64_t points() const;  // 4 floats per point, of the last pose

  // Headers of the trace programs (NVRTC).
  static const char* const* headers();
  static const char* const* headerNames();
  static constexpr int kHeaders = 2;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lusdview
