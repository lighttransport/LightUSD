// SPDX-License-Identifier: Apache-2.0
#include "lusdr_gpu_common.hh"

#include <cmath>
#include <set>
#include <iostream>
#include <utility>

#include "../../examples/lusdview/vk/vk_renderer.hh"
#include "gpu_material_abi.h"
#include "image-writer.hh"
#include "light3d/math.h"
#include "lusdr_camera.hh"

namespace lusdr {

namespace {

bool supportsRasterGraph(const lusdview::MaterialXGraphRuntimeCPU& graph) {
  using Op = lusdview::MaterialXGraphOpCPU;
  if (!graph.valid || graph.nodes.size() > LIGHTUSD_GPU_GRAPH_MAX_NODES) return false;
  std::set<int> images;
  for (const auto& node : graph.nodes) {
    // These are the operators implemented in the Vulkan mesh material shader.
    if (node.op > Op::Convert && node.op != Op::Swizzle && node.op != Op::RampLR &&
        node.op != Op::RampTB && node.op != Op::Distance && node.op != Op::SafePower)
      return false;
    if (!node.imagePath.empty() && node.textureId < 0) return false;
    if (node.textureId >= 0) images.insert(node.textureId);
  }
  return images.size() <= 8;
}

}  // namespace

bool RunSharedVulkanRaster(const Options& options,
                           const std::vector<Vec3>& base_colors,
                           const std::vector<RTPreviewStats::MeshGeometry>& geometry,
                           const std::vector<ResolvedMat>& materials,
                           const std::vector<Texture>& textures,
                           const LightCache& lights, const CameraFrame& camera,
                           int height) {
  lusdview::DrawScene scene;
  if (!BuildSharedDrawScene(base_colors, geometry, materials, textures, lights,
                            options.input, &scene)) {
    std::cerr << "No compatible geometry for Vulkan raster.\n";
    return false;
  }
  for (auto& material : scene.materials) {
    if (material.materialXGraph.valid && !supportsRasterGraph(material.materialXGraph))
      material.materialXGraph = {};
  }
  const int width = options.width;
  lusdview::VulkanRenderer renderer;
  if (options.vulkan_device >= 0) {
    lusdview::RendererDevicePreference preference;
    preference.vulkanDevice = std::to_string(options.vulkan_device);
    renderer.setDevicePreference(preference);
  }
  renderer.setHeadlessSize(width, height);
  std::string error;
  if (!renderer.init(nullptr, &error)) {
    std::cerr << "Offscreen Vulkan raster unavailable: " << error << "\n";
    return false;
  }
  renderer.resizeViewport(width, height);
  renderer.beginScene(scene.materials, static_cast<int>(scene.textures.size()));
  for (size_t i = 0; i < scene.textures.size(); ++i)
    renderer.uploadTexture(static_cast<int>(i), scene.textures[i]);
  for (const auto& mesh : scene.meshes) renderer.appendMesh(mesh);
  renderer.setLights(scene.lights, scene.meshes.size());
  const light3d::Vec3 eye{camera.origin.x, camera.origin.y, camera.origin.z};
  const light3d::Vec3 forward{camera.forward.x, camera.forward.y, camera.forward.z};
  const light3d::Vec3 up{camera.up.x, camera.up.y, camera.up.z};
  const auto view = light3d::lookAt(eye, eye + forward, up);
  const auto proj = CameraProjectionZeroOne(camera, float(width) / float(height));
  lusdview::RenderFrameParams params;
  params.view = view.m;
  params.proj = proj.m;
  params.exposure = options.exposure;
  params.materialXFrame = std::isfinite(options.timecode) ? float(options.timecode) : 0.0f;
  params.materialXTime = params.materialXFrame / 24.0f;
  params.mode = options.rt_debug_aov == 14 ? lusdview::RenderMode::Albedo
                                          : lusdview::RenderMode::Shaded;
  params.cameraPos[0] = eye.x;
  params.cameraPos[1] = eye.y;
  params.cameraPos[2] = eye.z;
  params.clearColor[0] = options.bg.x;
  params.clearColor[1] = options.bg.y;
  params.clearColor[2] = options.bg.z;
  if (params.mode == lusdview::RenderMode::Albedo) params.clearColor[3] = 0.0f;
  renderer.renderFrame(params);
  renderer.presentOffscreen();
  std::vector<uint8_t> rgba;
  int capture_width = 0, capture_height = 0;
  if (!renderer.captureViewport(&rgba, &capture_width, &capture_height)) {
    std::cerr << "Vulkan raster readback failed.\n";
    return false;
  }
  lightusd::Image image;
  image.width = capture_width;
  image.height = capture_height;
  image.bpp = 8;
  image.channels = 4;
  image.data = std::move(rgba);
  lightusd::image::WriteOption write;
  write.format = lightusd::image::WriteImageFormat::Autodetect;
  const auto result = lightusd::image::WriteImageToFile(options.output, image, write);
  if (!result) {
    std::cerr << "Vulkan raster image write failed: " << result.error() << "\n";
    return false;
  }
  ReportGpuMaterialGraphs(materials, scene);
  std::cerr << "backend: shared Vulkan raster (" << renderer.caps().gpu_name << ")\n";
  return true;
}

}  // namespace lusdr
