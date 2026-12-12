// SPDX-License-Identifier: Apache-2.0
// lusdview -- headless D3D12 compute path tracer (doc/d3d12-slang-plan.md M3).
// Runs the native Slang compute-BVH kernel (slang/rt/vk/swbvh_path*.slang,
// compiled to DXIL) on the same packed scene the Vulkan compute-BVH host
// uploads (BuildHostScene + sw_bvh_scene.hh). Software BVH only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace lusdview {

struct DrawScene;

struct D3D12TraceParams {
  float invViewProj[16];  // column-major, as the Vulkan push block
  float camPos[3];
  float lightDir[3];
  float clearColor[4];  // sRGB background
  float focusDistance{0.0f};
  float apertureRadius{0.0f};
  uint32_t samples{1};
  uint32_t maxDepth{6};
  uint32_t rrDepth{3};
  uint32_t seed{1};
  uint32_t maxSubsurfaceEvents{16};
  // Rows in the first tile of each frame (0 = whole frame). Tiles then adapt
  // to about 0.4 s per GPU job, under the Windows watchdog (TDR): fixed
  // 32-row bands of a 256^2 bubblegum sample reached 2.4 s on the RX 570.
  uint32_t bandRows{32};
};

class D3D12RayTracer {
 public:
  D3D12RayTracer();
  ~D3D12RayTracer();
  D3D12RayTracer(const D3D12RayTracer&) = delete;
  D3D12RayTracer& operator=(const D3D12RayTracer&) = delete;

  // adapterIndex < 0: highest-performance adapter.
  bool init(int adapterIndex, std::string* err);
  // --gsplat-kernel cycles: trace Gaussian points as Cycles splats (t280-283).
  void setGsplatKernel(bool cycles, bool srgb) { gsplatCycles_ = cycles; gsplatSrgb_ = srgb; }
  bool build(const DrawScene& scene, uint32_t purposeVisibleMask,
             size_t textureBudgetBytes, std::string* err);
  // Path-trace `params.samples` samples at w x h and return the mean linear
  // RGBA (alpha = 1).
  bool trace(const D3D12TraceParams& params, int w, int h,
             std::vector<float>* linearRgba, std::string* err);

  const std::string& adapterName() const;
  size_t triangleCount() const;
  bool usesMaterialXShader() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  bool gsplatCycles_{false}, gsplatSrgb_{false};
};

}  // namespace lusdview
