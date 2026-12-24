// SPDX-License-Identifier: Apache-2.0
// Camera and shadow rays of lusdview --cuda --moving-curves on the hardware linear swept
// spheres of NVIDIA RTX 50 GPUs (VK_NV_ray_tracing_linear_swept_spheres).
// CUDA writes the rays and shades the hits; Vulkan, on the same GPU and memory,
// traces them. Linux only; elsewhere, or without the extension, create() fails
// and the CUDA programs trace the rays.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "moving_curves.hh"

namespace lusdview {

class CudaSweptSpheres {
 public:
  CudaSweptSpheres();
  ~CudaSweptSpheres();

  // All calls need the tracer's context to be current.
  // cuDevice: a CUdevice; triOffset, instance: those of the hits.
  // clipValues: PackCurveScalars, or empty. Copies the points, of 4 floats each,
  // from the CUDA address devicePoints.
  bool create(const MovingCurveLayout& layout, const std::vector<float>& clipValues, uint64_t devicePoints,
              int cuDevice, int triOffset, int instance, std::string* err);
  // Shows only the parts of the curves with values in [lo, hi], from the next trace on.
  void setClip(bool on, float lo, float hi);
  // Takes the pose: 4 floats per point, on the device and in host memory. Refits
  // the tree, or builds it once the points have drifted apart. Waits for it.
  bool pose(uint64_t devicePoints, const float* points, std::string* err);
  // Buffers for a frame, as CUDA addresses: rays (8 floats) and hits (20 bytes,
  // then 4 per light and pixel). lights: those that cast shadows.
  bool frame(int w, int h, int lights, uint64_t* rays, uint64_t* hits, std::string* err);
  // Traces the frame's camera rays, or the shadow rays of all its lights. The
  // caller has waited for the kernel that wrote them.
  bool trace(bool shadows, std::string* err);

  // CUDA addresses of the points (4 floats), the first point of each segment and
  // the clip values. pose() with these points copies nothing.
  uint64_t points() const;
  uint64_t segments() const;
  uint64_t clipValues() const;
  bool active() const;       // a pose is ready to be traced
  size_t deviceBytes() const;
  void destroy();            // the scene's buffers
  void releaseDevice();      // everything, before the context goes away

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lusdview
