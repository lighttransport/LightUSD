// SPDX-License-Identifier: Apache-2.0
#include "lusdr_gpu_common.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <thread>
#include <iostream>
#include <utility>

#include "renderer.hh"
#ifdef HAVE_SHARED_VK_RASTER
#include "vk/vk_renderer.hh"
#endif
#include "gpu_material_abi.h"
#include "image-writer.hh"
#include "light3d/math.h"
#include "lusdr_camera.hh"

namespace lusdr {

namespace {
#ifdef HAVE_SHARED_VK_RASTER

bool supportsVulkanRasterGraph(const lusdview::MaterialXGraphRuntimeCPU& graph) {
  using Op = lusdview::MaterialXGraphOpCPU;
  if (!graph.valid || graph.nodes.size() > LIGHTUSD_GPU_GRAPH_MAX_NODES) return false;
  std::set<int> images;
  for (const auto& node : graph.nodes) {
    // These are the operators implemented in the Vulkan mesh material shader.
    if (node.op > Op::Convert && node.op != Op::Swizzle && node.op != Op::RampLR &&
        node.op != Op::RampTB && node.op != Op::Distance && node.op != Op::SafePower) {
      return false;
    }
    if (!node.imagePath.empty() && node.textureId < 0) return false;
    if (node.textureId >= 0) images.insert(node.textureId);
  }
  return images.size() <= 8;
}

#endif
}  // namespace

bool RunSharedRaster(const Options& options,
                           const std::vector<Vec3>& base_colors,
                           const std::vector<RTPreviewStats::MeshGeometry>& geometry,
                           const std::vector<ResolvedMat>& materials,
                           const std::vector<Texture>& textures,
                           const LightCache& lights, const CameraFrame& camera,
                           int height) {
  const char* name = options.metal_raster ? "Metal" : "Vulkan";
  std::unique_ptr<lusdview::Renderer> renderer;
#ifdef HAVE_SHARED_METAL_RASTER
  if (options.metal_raster) renderer = lusdview::CreateMetalRenderer();
#endif
#ifdef HAVE_SHARED_VK_RASTER
  if (options.vulkan_raster) {
    auto vulkan = std::make_unique<lusdview::VulkanRenderer>();
    vulkan->setRasterTransmissionMode(options.raster_storm_opacity
        ? lusdview::RasterTransmissionMode::StormOpacity
        : lusdview::RasterTransmissionMode::Native);
    renderer = std::move(vulkan);
    if (options.vulkan_device >= 0) {
      lusdview::RendererDevicePreference preference;
      preference.vulkanDevice = std::to_string(options.vulkan_device);
      renderer->setDevicePreference(preference);
    }
  }
#endif
  if (!renderer) return false;
  if (options.raster_transparency_explicit) {
    renderer->setTransparencyMode(options.raster_weighted_transparency
        ? lusdview::TransparencyMode::Weighted
        : lusdview::TransparencyMode::Sorted);
  }
  lusdview::DrawScene scene;
  if (!BuildSharedDrawScene(base_colors, geometry, materials, textures, lights,
                            options.asset_base_dir.empty()
                                ? options.input
                                : options.asset_base_dir + "/scene.usda",
                            &scene, GpuTextureTarget::Raster)) {
    std::cerr << "No compatible geometry for " << name << " raster.\n";
    return false;
  }
#ifdef HAVE_SHARED_VK_RASTER
  if (options.vulkan_raster) {
    for (size_t i = 0; i < scene.materials.size(); ++i) {
      auto& material = scene.materials[i];
      if (material.materialXGraph.valid && !supportsVulkanRasterGraph(material.materialXGraph))
        material.materialXGraph = {};
      if (options.reference_camera_light && i < materials.size()) {
        material.referenceCameraFallback = static_cast<float>(materials[i].fallback_material);
        material.referenceCameraPreviewSurface = materials[i].is_preview_surface;
      }
    }
  }
#endif
  if (options.metal_raster) {
    // BuildSharedDrawScene uses the asset filename while resolving graph
    // images. The diagnostic contract reports the material's USD prim path.
    for (size_t i = 0; i < std::min(materials.size(), scene.materials.size()); ++i)
      scene.materials[i].absPath = materials[i].material_path;
  }
  const int width = options.width;
  renderer->setHeadlessSize(width, height);
  std::string error;
  if (!renderer->init(nullptr, &error)) {
    std::cerr << "Offscreen " << name << " raster unavailable: " << error << "\n";
    return false;
  }
  renderer->resizeViewport(width, height);
  renderer->beginScene(scene.materials, static_cast<int>(scene.textures.size()));
  for (size_t i = 0; i < scene.textures.size(); ++i)
    renderer->uploadTexture(static_cast<int>(i), scene.textures[i]);
  for (const auto& mesh : scene.meshes) renderer->appendMesh(mesh);
  renderer->setLights(scene.lights, scene.meshes.size());
  if (!renderer->sceneUploadError().empty()) {
    std::cerr << name << " scene upload failed: " << renderer->sceneUploadError() << "\n";
    return false;
  }
  const light3d::Vec3 eye{camera.origin.x, camera.origin.y, camera.origin.z};
  const light3d::Vec3 forward{camera.forward.x, camera.forward.y, camera.forward.z};
  const light3d::Vec3 up{camera.up.x, camera.up.y, camera.up.z};
  const auto view = light3d::lookAt(eye, eye + forward, up);
  const auto proj = CameraProjectionZeroOne(camera, float(width) / float(height));
  lusdview::RenderFrameParams params;
  params.view = view.m;
  params.proj = proj.m;
  // Raster exposure is in stops. Zero stops preserves the linear light level.
  params.exposure = options.exposure_explicit ? options.exposure : 0.0f;
  params.rasterAmbient = options.ambient_explicit ? options.ambient : 0.12f;
  params.materialXFrame = std::isfinite(options.timecode) ? float(options.timecode) : 0.0f;
  params.materialXTime = params.materialXFrame / 24.0f;
  params.mode = options.rt_debug_aov == 14
                    ? lusdview::RenderMode::Albedo
                    : options.rt_debug_aov == 18
                          ? lusdview::RenderMode::Normals
                          : options.rt_debug_aov == 19
                                ? lusdview::RenderMode::NormalTexture
                                : options.rt_debug_aov == 20
                                      ? lusdview::RenderMode::GraphNormal
                                      : options.rt_debug_aov == 21
                                            ? lusdview::RenderMode::BaseNormal
                                            : options.rt_debug_aov == 22
                                                  ? lusdview::RenderMode::MaterialTerms
                                            : options.rt_debug_aov == 23
                                                  ? lusdview::RenderMode::Roughness
                                            : options.rt_debug_aov == 24
                                                  ? lusdview::RenderMode::Metallic
                                            : options.rt_debug_aov == 25
                                                  ? lusdview::RenderMode::CoatColor
                                            : options.rt_debug_aov == 26
                                                  ? lusdview::RenderMode::CoatRoughness
                          : lusdview::RenderMode::Shaded;
  params.cameraPos[0] = eye.x;
  params.cameraPos[1] = eye.y;
  params.cameraPos[2] = eye.z;
  // The raster framebuffer is UNORM and shaded fragments are encoded to sRGB
  // by the shader. -bg is specified in linear RGB, so encode the clear value
  // too; otherwise the same background is much darker than the CPU render.
  const bool encode_background = params.mode == lusdview::RenderMode::Shaded;
  const auto clear_channel = [encode_background](float value) {
    if (!encode_background) return value;
    const float linear = std::max(0.0f, std::min(1.0f, value));
    return linear <= 0.0031308f ? 12.92f * linear
                                : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
  };
  params.clearColor[0] = clear_channel(options.bg.x);
  params.clearColor[1] = clear_channel(options.bg.y);
  params.clearColor[2] = clear_channel(options.bg.z);
  if (params.mode == lusdview::RenderMode::Albedo) params.clearColor[3] = 0.0f;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  for (;;) {
    renderer->renderFrame(params);
    renderer->presentOffscreen();
    if (!options.raster_weighted_transparency) break;
    const auto status = renderer->transparencyStatus();
    if (status.active) break;
    if (!status.supported || !status.error.empty() ||
        std::chrono::steady_clock::now() >= deadline) {
      std::cerr << "Weighted raster transparency unavailable: "
                << (status.error.empty() ? status.phase : status.error) << "\n";
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (options.raster_weighted_transparency)
    std::cerr << "raster transparency: weighted\n";
  else if (options.raster_transparency_explicit)
    std::cerr << "raster transparency: sorted\n";
  std::vector<uint8_t> rgba;
  int capture_width = 0, capture_height = 0;
  if (!renderer->captureViewport(&rgba, &capture_width, &capture_height)) {
    std::cerr << name << " raster readback failed.\n";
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
    std::cerr << name << " raster image write failed: " << result.error() << "\n";
    return false;
  }
  if (options.vulkan_raster) ReportGpuMaterialGraphs(materials, scene);
  std::cerr << "backend: shared " << name << " raster (" << renderer->caps().gpu_name << ")\n";
  return true;
}

}  // namespace lusdr
