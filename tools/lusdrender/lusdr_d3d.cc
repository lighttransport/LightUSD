// SPDX-License-Identifier: Apache-2.0
// lusdrender — LightRT Direct3D 11 / 12 backends (GPU BVH traversal via
// lightrt_c_d3d11 / lightrt_c_d3d12). Compiles to nothing unless HAVE_D3D11 or
// HAVE_D3D12 is defined.
//
// Both trace every primary ray of the frame in one GPU submission per bounded
// geometry chunk and shade on the host through RunGpuComputeChunked, the same
// path as the Vulkan compute trace, so -d3d, -d3d12 and -vk give the same image.
#if defined(HAVE_D3D11) || defined(HAVE_D3D12)
#include <iostream>
#include <string>
#include <vector>

#include "lusdr_context.hh"
#include "lusdr_gpu_common.hh"
#ifdef HAVE_D3D11
#include "lightrt_c_d3d11.h"
#endif
#ifdef HAVE_D3D12
#include "lightrt_c_d3d12.h"
#endif

namespace lusdr {

namespace {

// Engine-specific create/trace/destroy behind one interface.
template <class Engine>
struct D3DApi {
  Engine *(*create)(int, lrt_result *);
  void (*destroy)(Engine *);
  const char *(*device_name)(const Engine *);
  const char *(*last_error)(const Engine *);
  int (*trace)(Engine *, const lrt_tri_scene *, const lrt_ray *, uint32_t, lrt_hit *,
               lrt_result *);
};

template <class Engine>
bool RunWith(const D3DApi<Engine> &api, const char *name, const char *label,
             const Options &opt, const std::vector<Vec3> &base_colors,
             std::vector<RTPreviewStats::MeshGeometry> &geos,
             const std::vector<ResolvedMat> &materials, const std::vector<Texture> &textures,
             const CameraFrame &camera, int height) {
  lrt_result err = LRT_RESULT_OK;
  Engine *dev = api.create(/*prefer_discrete=*/1, &err);
  if (!dev) {
    std::cerr << "Failed to create LightRT " << name << " engine (err=" << int(err) << ").\n";
    return false;
  }
  std::cerr << name << " device: " << api.device_name(dev) << "\n";
  GpuComputeTracer tracer;
  tracer.name = name;
  tracer.backend_label = label;
  tracer.trace = [&api, dev](const lrt_tri_scene *scene, const std::vector<lrt_ray> &rays,
                             std::vector<lrt_hit> *hits, std::string *error) {
    lrt_result rc = LRT_RESULT_OK;
    const int traced = api.trace(dev, scene, rays.data(), uint32_t(rays.size()),
                                 hits->data(), &rc);
    if (traced < 0) {
      *error = std::string(api.last_error(dev)) + " (err=" + std::to_string(int(rc)) + ")";
      return false;
    }
    return true;
  };
  const bool ok = RunGpuComputeChunked(opt, base_colors, geos, materials, textures, camera,
                                       height, opt.gpu_triangle_chunk, tracer);
  api.destroy(dev);
  return ok;
}

}  // namespace

bool RunD3DLightRT(const Options &opt, const std::vector<Vec3> &base_colors,
                   std::vector<RTPreviewStats::MeshGeometry> &geos,
                   const std::vector<ResolvedMat> &materials,
                   const std::vector<Texture> &textures, const CameraFrame &camera,
                   int height) {
#ifdef HAVE_D3D12
  if (opt.d3d_version == 12) {
    const D3DApi<lrt_d3d12_engine> api{lrt_d3d12_engine_create, lrt_d3d12_engine_destroy,
                                       lrt_d3d12_engine_device_name,
                                       lrt_d3d12_engine_last_error, lrt_d3d12_trace_scene};
    return RunWith(api, "Direct3D 12", "LightRT D3D12", opt, base_colors, geos, materials,
                   textures, camera, height);
  }
#endif
#ifdef HAVE_D3D11
  if (opt.d3d_version == 11) {
    const D3DApi<lrt_d3d11_engine> api{lrt_d3d11_engine_create, lrt_d3d11_engine_destroy,
                                       lrt_d3d11_engine_device_name,
                                       lrt_d3d11_engine_last_error, lrt_d3d11_trace_scene};
    return RunWith(api, "Direct3D 11", "LightRT D3D11", opt, base_colors, geos, materials,
                   textures, camera, height);
  }
#endif
  std::cerr << "Direct3D " << opt.d3d_version << " backend is not built.\n";
  return false;
}

}  // namespace lusdr
#endif  // HAVE_D3D11 || HAVE_D3D12
