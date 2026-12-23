// SPDX-License-Identifier: Apache-2.0
// lusdview --moving-curves on CUDA: the points of all moving carriers on the
// device, and a tree over them that is built there for every pose.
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
  // Compiles the build kernels (once), allocates and builds the first tree.
  bool create(const MovingCurveLayout& layout, const float* points, int compileArch, void* stream,
              std::string* err);
  // A new pose: layout.pointCount * 4 floats. Waits for the tree.
  bool rebuild(const float* points, std::string* err);
  void destroy();         // the scene's buffers
  void releaseProgram();  // before the context goes away

  bool active() const;
  size_t deviceBytes() const;
  // The kernel globals luCv (cv_view) and luCvSegs.
  const void* view(size_t* bytes) const;
  uint64_t segments() const;

  // Headers of the trace programs (NVRTC).
  static const char* const* headers();
  static const char* const* headerNames();
  static constexpr int kHeaders = 2;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lusdview
