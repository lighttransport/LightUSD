// SPDX-License-Identifier: Apache-2.0
#include "render/renderer.hh"

#include <algorithm>
#include <cstring>

#include "../../lusdview/renderer.hh"
#ifdef LUSDQUICKLOOK_HAVE_VULKAN
#include "vk/vk_renderer.hh"
#endif
#include "light3d/math.h"
#include "lightrt_mtlx_bridge.hh"

namespace lusdql {
namespace {

using lusdview::DrawMaterialCPU;
using lusdview::RenderMode;

RenderMode materialView(ShadingMode mode) {
  switch (mode) {
    case ShadingMode::Albedo: return RenderMode::Albedo;
    case ShadingMode::Normal: return RenderMode::Normals;
    case ShadingMode::Uv: return RenderMode::Uv;
    case ShadingMode::Roughness: return RenderMode::Roughness;
    case ShadingMode::Metallic: return RenderMode::Metallic;
    case ShadingMode::Depth: return RenderMode::Depth;
    case ShadingMode::Shaded: return RenderMode::Shaded;
  }
  return RenderMode::Shaded;
}

DrawMaterialCPU convertMaterial(const QlMaterial& src) {
  DrawMaterialCPU dst;
  dst.absPath = src.material_path;
  std::copy_n(src.base_color, 3, dst.baseColor);
  std::copy_n(src.emissive, 3, dst.emissive);
  dst.roughness = src.roughness;
  dst.metallic = src.metallic;
  dst.alpha = src.opacity;
  dst.alphaMode = static_cast<int>(src.alpha_mode);
  dst.alphaCutoff = src.alpha_cutoff;
  dst.baseColorTex = src.base_color_tex;
  dst.roughnessTex = src.roughness_tex;
  dst.metallicTex = src.metallic_tex;
  dst.emissiveTex = src.emissive_tex;
  dst.normalTex = src.normal_tex;
  dst.opacityTex = src.opacity_tex;
  dst.roughnessChannel = src.roughness_channel;
  dst.metallicChannel = src.metallic_channel;
  dst.opacityChannel = src.opacity_channel;
  dst.hasOpenPBRSurface = src.openpbr;
  if (src.raster_graph) dst.materialXGraph = *src.raster_graph;
  if (src.openpbr) {
    dst.hasLightRtOpenPBR = true;
    dst.lightRtOpenPBR = src.raster_pbr;
    auto& pbr = dst.lightRtOpenPBR;
    if (dst.baseColorTex >= 0) std::fill_n(pbr.baseColor, 3, 1.0f);
    if (dst.emissiveTex >= 0) std::fill_n(pbr.emissionColor, 3, 1.0f);
    if (dst.metallicTex >= 0) pbr.metalness = 1.0f;
    if (dst.roughnessTex >= 0) pbr.specularRoughness = 1.0f;
    if (dst.opacityTex >= 0) pbr.opacity = 1.0f;
  } else {
    lusdview::BakeRealtimePbrMaterial(&dst);
  }
  return dst;
}

class SharedRasterRenderer final : public Renderer {
 public:
  SharedRasterRenderer(std::unique_ptr<lusdview::Renderer> renderer,
                       const char* name, uint64_t gpu_budget)
      : renderer_(std::move(renderer)), name_(name), gpu_budget_(gpu_budget) {}

  bool Init(int width, int height, const RenderSettings& settings,
            std::string* error) override {
    width_ = width;
    height_ = height;
    settings_ = settings;
    renderer_->setHeadlessSize(width, height);
    if (!renderer_->init(nullptr, error)) return false;
    renderer_->resizeViewport(width, height);
    return true;
  }

  void Resize(int width, int height) override {
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    renderer_->resizeViewport(width, height);
    dirty_ = true;
  }

  void SetScene(const QlScene* scene) override {
    scene_ = scene;
    error_.clear();
    renderer_->clearSceneUploadError();
    resources_ready_ = false;
    dirty_ = true;
  }

  void SyncScene() override {
    if (!scene_ || !error_.empty()) return;
    const auto frame_bytes = uint64_t(width_) * uint64_t(height_) * 32u;
    const auto scene_bytes = scene_->ByteSize();
    if (scene_bytes > gpu_budget_ || frame_bytes > gpu_budget_ - scene_bytes) {
      error_ = std::string("scene exceeds ") + name_ + " preview budget";
      return;
    }
    if (!resources_ready_) {
      UploadResources();
      uploaded_meshes_ = 0;
      resources_ready_ = true;
    }
    if (uploaded_meshes_ == scene_->meshes.size()) return;
    for (; uploaded_meshes_ < scene_->meshes.size(); ++uploaded_meshes_) {
      const auto& src = scene_->meshes[uploaded_meshes_];
      lusdview::DrawMeshCPU mesh;
      mesh.absPath = src.prim_path;
      mesh.doubleSided = true;
      mesh.geometricNormal = src.normals.empty();
      std::fill_n(mesh.world, 16, 0.0f);
      mesh.world[0] = mesh.world[5] = mesh.world[10] = mesh.world[15] = 1.0f;
      std::copy_n(src.bounds.lo, 3, mesh.aabbMin);
      std::copy_n(src.bounds.hi, 3, mesh.aabbMax);
      mesh.vertices.reserve(src.positions.size() / 3);
      for (size_t v = 0; v < src.positions.size() / 3; ++v) {
        const float* p = &src.positions[v * 3];
        const float fallback[]{0.0f, 1.0f, 0.0f};
        const float* n = src.normals.empty() ? fallback : &src.normals[v * 3];
        const float u = src.uvs.empty() ? 0.0f : src.uvs[v * 2];
        const float t = src.uvs.empty() ? 0.0f : src.uvs[v * 2 + 1];
        mesh.vertices.push_back({p[0], p[1], p[2], n[0], n[1], n[2], u, t});
      }
      mesh.indices.assign(src.indices.begin(), src.indices.end());
      mesh.submeshes.push_back({0, uint32_t(mesh.indices.size()), src.material_id});
      renderer_->appendMesh(mesh);
    }
    if (!renderer_->sceneUploadError().empty()) error_ = renderer_->sceneUploadError();
    dirty_ = true;
  }

  void SetCamera(const OrbitCamera& camera) override {
    dirty_ = dirty_ || camera.Differs(camera_);
    camera_ = camera;
  }

  void SetSettings(const RenderSettings& settings) override {
    settings_ = settings;
    dirty_ = true;
  }

  RenderStatus RenderStep(double) override {
    RenderStatus status;
    if (!error_.empty()) {
      status.device_lost = true;
      status.error = error_;
      return status;
    }
    if (!dirty_) {
      status.converged = true;
      status.samples_done = status.samples_target = status.tiles_done = status.tiles_total = 1;
      return status;
    }
    float eye[3], right[3], up[3], forward[3];
    camera_.Eye(eye);
    camera_.Basis(right, up, forward);
    const auto view = light3d::lookAt({eye[0], eye[1], eye[2]},
                    {camera_.target[0], camera_.target[1], camera_.target[2]},
                    {up[0], up[1], up[2]});
    const auto proj = light3d::perspectiveZeroOne(camera_.fov_y,
                    float(width_) / float(height_), camera_.near_clip, camera_.far_clip);
    lusdview::RenderFrameParams params;
    params.view = view.m;
    params.proj = proj.m;
    params.mode = materialView(settings_.mode);
    if (settings_.capture_foreground) std::fill_n(params.clearColor, 4, 0.0f);
    params.exposure = settings_.exposure;
    std::copy_n(eye, 3, params.cameraPos);
    renderer_->renderFrame(params);
    renderer_->presentOffscreen();
    int w = 0, h = 0;
    if (!renderer_->captureViewport(&rgba_, &w, &h) || w != width_ || h != height_) {
      error_ = std::string(name_) + " viewport readback failed";
      status.device_lost = true;
      status.error = error_;
      return status;
    }
    pixels_.resize(size_t(w) * size_t(h));
    for (size_t i = 0; i < pixels_.size(); ++i) {
      const uint8_t* p = &rgba_[i * 4];
      const uint32_t alpha = settings_.capture_foreground ? p[3] : 255u;
      pixels_[i] = alpha << 24 | uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    }
    dirty_ = false;
    status.converged = status.produced_pixels = true;
    status.samples_done = status.samples_target = status.tiles_done = status.tiles_total = 1;
    return status;
  }

  const uint32_t* Pixels() const override { return pixels_.data(); }
  int width() const override { return width_; }
  int height() const override { return height_; }
  const char* Name() const override { return name_; }
  const char* DeviceName() const override { return renderer_->caps().gpu_name.c_str(); }

 private:
  void UploadResources() {
    std::vector<DrawMaterialCPU> materials;
    materials.reserve(scene_->materials.size());
    for (const auto& material : scene_->materials) materials.push_back(convertMaterial(material));
    renderer_->beginScene(materials, static_cast<int>(scene_->textures.size()));
    for (size_t i = 0; i < scene_->textures.size(); ++i) {
      const auto& src = scene_->textures[i];
      if (!src.valid()) continue;
      lusdview::DrawTextureCPU texture;
      texture.image.width = src.width;
      texture.image.height = src.height;
      texture.image.channels = 4;
      texture.image.data.assign(src.rgba.begin(), src.rgba.end());
      texture.srgb = src.srgb;
      renderer_->uploadTexture(static_cast<int>(i), texture);
    }
    std::vector<lusdview::DrawLightCPU> lights;
    for (const auto& src : scene_->lights) {
      if (src.type == QlLight::Type::Dome) continue;
      lusdview::DrawLightCPU light;
      using Type = lusdview::DrawLightCPU::Type;
      light.type = src.type == QlLight::Type::Distant ? Type::Distant : Type::Point;
      light.radius = src.radius;
      std::copy_n(src.position, 3, light.position);
      std::copy_n(src.direction, 3, light.direction);
      for (int lane = 0; lane < 3; ++lane)
        light.normalizedColor[lane] = light.effectiveColor[lane] = src.color[lane] * src.intensity;
      lights.push_back(light);
    }
    renderer_->setLights(lights, scene_->meshes.size());
  }

  std::unique_ptr<lusdview::Renderer> renderer_;
  const char* const name_;
  const QlScene* scene_ = nullptr;
  const uint64_t gpu_budget_;
  OrbitCamera camera_;
  RenderSettings settings_;
  int width_ = 1, height_ = 1;
  size_t uploaded_meshes_ = 0;
  bool resources_ready_ = false, dirty_ = true;
  std::string error_;
  std::vector<uint8_t> rgba_;
  std::vector<uint32_t> pixels_;
};

}  // namespace

#ifdef LUSDQUICKLOOK_HAVE_VULKAN
std::unique_ptr<Renderer> CreateVulkanRenderer(uint64_t gpu_budget) {
  return std::make_unique<SharedRasterRenderer>(
      std::make_unique<lusdview::VulkanRenderer>(), "vk", gpu_budget);
}
#endif

#ifdef LUSDQUICKLOOK_HAVE_METAL
std::unique_ptr<Renderer> CreateMetalRenderer(uint64_t gpu_budget) {
  return std::make_unique<SharedRasterRenderer>(
      lusdview::CreateMetalRenderer(), "metal", gpu_budget);
}
#endif

}  // namespace lusdql
