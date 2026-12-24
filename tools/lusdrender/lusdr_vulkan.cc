// SPDX-License-Identifier: Apache-2.0
// lusdrender — LightRT Vulkan backend (GPU BVH traversal via lightrt_c_vk).
// Compiles to nothing unless HAVE_VULKAN is defined. Geometry flatten, ray
// generation and shading are shared with the HIP backend (lusdr_gpu_common).
#ifdef HAVE_VULKAN
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>
#include <unordered_map>
#include <unordered_set>

#include "image-writer.hh"
#include "lightrt_mtlx_bridge.hh"
#include "light3d/math.h"
#include "lusdr_camera.hh"
#include "lusdr_gsplat_cycles.hh"
#include "lightrt_c_vk.h"
#include "lusdr_context.hh"
#include "lusdr_gpu_common.hh"
#include "displacement_bake.hh"

namespace lusdr {

namespace {

// Seconds since `t0`, for the -stats per-stage timing lines.
double SecsSince(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
      .count();
}


bool RunMaterialXPath(lrt_vk_engine *vk, lrt_vk_rtx_scene *rtx,
                      const Options &opt, const GpuTriScene &geometry,
                      const lusdview::DrawScene &scene,
                      const CameraFrame &camera, int height, const MixedGsplatFrame* splats) {
  std::vector<lusdview::DrawMaterialCPU> ray_materials = scene.materials;
  for (lusdview::DrawMaterialCPU &material : ray_materials)
    lusdview::RouteSemanticTextures(&material);
  const size_t material_count = std::max<size_t>(ray_materials.size(), 1u);
  std::vector<float> materials(
      material_count * static_cast<size_t>(lusdview::kLightRtOpenPBRFloats),
      0.0f);
  std::vector<float> graphs(material_count * lusdview::kRtMaterialGraphFloats,
                            0.0f);
  for (size_t i = 0; i < ray_materials.size(); ++i) {
    const lusdview::DrawMaterialCPU &m = ray_materials[i];
    float *dst = materials.data() +
                 i * static_cast<size_t>(lusdview::kLightRtOpenPBRFloats);
    lusdview::PackLightRtOpenPBR(m, dst);
    lusdview::PackMaterialXGraphRuntime(
        m, graphs.data() + i * lusdview::kRtMaterialGraphFloats);
  }
  if (ray_materials.empty()) {
    materials[0] = materials[1] = materials[2] = 0.5f;
    materials[3] = 1.0f;   // base weight
    materials[7] = 1.0f;   // specular weight
    materials[39] = 1.0f;  // opacity
    materials[42] = 0.55f; materials[43] = 1.5f;
  }
  if (opt.stats && !materials.empty()) {
    size_t graph_materials = 0;
    size_t graph_nodes = 0;
    for (size_t i = 0; i < material_count; ++i) {
      const size_t gb = i * static_cast<size_t>(lusdview::kRtMaterialGraphFloats);
      if (graphs[gb] > 0.0f) ++graph_materials;
      graph_nodes += static_cast<size_t>(std::max(graphs[gb], 0.0f));
    }
    std::cerr << "Vulkan material ABI: count=" << material_count
              << " base=" << materials[0] << "," << materials[1] << ","
              << materials[2] << " weight=" << materials[3]
              << " metal=" << materials[40]
              << " rough=" << materials[42]
              << " opacity=" << materials[39]
              << " graphMaterials=" << graph_materials
              << " graphNodes=" << graph_nodes << " firstRoutes=";
    for (int route = 0; route < lusdview::kRtMaterialGraphOutputCount; ++route)
      if (graphs[1 + route] >= 0.0f) std::cerr << route << ",";
    std::cerr << "\n";
  }

  std::vector<uint32_t> texels;
  std::vector<int32_t> texture_descs(scene.textures.size() * 8u, 0);
  const auto packed_pixel = [](const light3d::Image &image, size_t p) {
    const size_t base = p * static_cast<size_t>(std::max(image.channels, 1));
    const auto channel = [&](int c, uint8_t fallback) {
      return c < image.channels && base + static_cast<size_t>(c) < image.data.size()
                 ? image.data[base + static_cast<size_t>(c)] : fallback;
    };
    return uint32_t(channel(0, 255u)) |
           (uint32_t(channel(1, channel(0, 255u))) << 8u) |
           (uint32_t(channel(2, channel(0, 255u))) << 16u) |
           (uint32_t(channel(3, 255u)) << 24u);
  };
  for (size_t i = 0; i < scene.textures.size(); ++i) {
    const lusdview::DrawTextureCPU &t = scene.textures[i];
    const light3d::Image *image = &t.image;
    int32_t *d = texture_descs.data() + i * 8u;
    d[0] = static_cast<int32_t>(texels.size());
    d[3] = t.wrapS; d[4] = t.wrapT; d[5] = t.srgb ? 1 : 0;
    if (t.isUdim && !t.udimTiles.empty()) {
      uint32_t min_u = 65535u, min_v = 65535u, max_u = 0u, max_v = 0u;
      for (const lusdview::DrawUdimTileCPU &tile : t.udimTiles) {
        min_u = std::min(min_u, tile.u); min_v = std::min(min_v, tile.v);
        max_u = std::max(max_u, tile.u); max_v = std::max(max_v, tile.v);
      }
      const int tile_w = std::max(t.udimTileWidth, t.udimTiles.front().image.width);
      const int tile_h = std::max(t.udimTileHeight, t.udimTiles.front().image.height);
      const uint32_t grid_w = max_u - min_u + 1u;
      const uint32_t grid_h = max_v - min_v + 1u;
      d[1] = tile_w * static_cast<int>(grid_w);
      d[2] = tile_h * static_cast<int>(grid_h);
      d[6] = -1 - static_cast<int32_t>((min_u & 0xffffu) | (min_v << 16u));
      d[7] = static_cast<int32_t>((grid_w & 0xffffu) | (grid_h << 16u));
      const size_t atlas_start = texels.size();
      texels.resize(atlas_start + static_cast<size_t>(d[1]) *
                                      static_cast<size_t>(d[2]), 0u);
      for (const lusdview::DrawUdimTileCPU &tile : t.udimTiles) {
        const light3d::Image &src = tile.image;
        const uint32_t ox = (tile.u - min_u) * static_cast<uint32_t>(tile_w);
        const uint32_t oy = (tile.v - min_v) * static_cast<uint32_t>(tile_h);
        for (int y = 0; y < std::min(src.height, tile_h); ++y)
          for (int x = 0; x < std::min(src.width, tile_w); ++x) {
            const size_t dst = atlas_start +
                static_cast<size_t>(oy + static_cast<uint32_t>(y)) * d[1] +
                ox + static_cast<uint32_t>(x);
            texels[dst] = packed_pixel(src, static_cast<size_t>(y) * src.width + x);
          }
      }
      continue;
    }
    d[1] = image->width; d[2] = image->height;
    if (t.isPtex) {
      // Reserved ints carry (rect-table texel offset + 1) and
      // faceCount | (mipLevels << 24). Each face owns `mipLevels` consecutive
      // 10-texel table entries (x,y,w,h,baseMip), so the shader can select a
      // per-face minification level from the ray footprint.
      d[6] = static_cast<int32_t>(t.ptexRectTexelOffset) + 1;
      d[7] = static_cast<int32_t>((t.ptexFaces & 0xffffffu) |
                                  ((t.ptexMipLevels & 0xffu) << 24));
    }
    const size_t pixels = static_cast<size_t>(std::max(image->width, 0)) *
                          static_cast<size_t>(std::max(image->height, 0));
    for (size_t p = 0; p < pixels; ++p) texels.push_back(packed_pixel(*image, p));
  }
  std::vector<float> lights;
  size_t geometry_lights = 0;
  for (const lusdview::DrawLightCPU &light : scene.lights) {
    int env_texture = light.envmapTexture;
    const auto& ibl = light.ibl;
    if (light.type == lusdview::DrawLightCPU::Type::Dome &&
        !ibl.envLatlongRgbe.empty()) {
      env_texture = static_cast<int>(texture_descs.size() / 8u);
      texture_descs.insert(texture_descs.end(), {
          static_cast<int32_t>(texels.size()), ibl.envLatlongWidth,
          ibl.envLatlongHeight, 1, 0, 2, 0, 0});
      // RGBE encodes scene-linear HDR radiance in the same storage as RGBA8.
      const std::vector<uint8_t>& data = ibl.envLatlongRgbe;
      for (size_t offset = 0; offset < data.size(); offset += 4) {
        texels.push_back(uint32_t(data[offset]) |
                         (uint32_t(data[offset + 1]) << 8u) |
                         (uint32_t(data[offset + 2]) << 16u) |
                         (uint32_t(data[offset + 3]) << 24u));
      }
    }
    const bool geometry_light = light.type == lusdview::DrawLightCPU::Type::Geometry;
    const bool distant_light = light.type == lusdview::DrawLightCPU::Type::Distant;
    // The cylinder has no emitting face along -Z. Its axial direction is +X.
    const float *axis = light.type == lusdview::DrawLightCPU::Type::Cylinder
                            ? light.transform : light.direction;
    float orientation = light.angle;
    if (light.type == lusdview::DrawLightCPU::Type::Rect) {
      // Encode the local X axis as a roll about the emission direction.
      // The shader reconstructs it from the same reference frame.
      const Vec3 local_x{light.transform[0], light.transform[1], light.transform[2]};
      const Vec3 emission{axis[0], axis[1], axis[2]};
      const Vec3 reference = std::abs(emission.z) < 0.9f ? Vec3{0, 0, 1}
                                                         : Vec3{0, 1, 0};
      const Vec3 tangent = Normalize(Cross(reference, emission));
      const Vec3 bitangent = Cross(emission, tangent);
      orientation = std::atan2(Dot(local_x, bitangent), Dot(local_x, tangent)) *
                    57.2957795131f;
    }
    // Non-dome lights use the otherwise unused texture lane for shadow flags.
    const float texture_or_shadow = light.type == lusdview::DrawLightCPU::Type::Dome
                                        ? static_cast<float>(env_texture)
                                        : (light.shadowEnable ? -1.0f : -2.0f);
    geometry_lights += geometry_light ? 1u : 0u;
    lights.insert(lights.end(), {
        light.position[0], light.position[1], light.position[2],
        static_cast<float>(light.type),
        axis[0], axis[1], axis[2],
        geometry_light ? static_cast<float>(light.geometryTriOffset) : light.radius,
        light.effectiveColor[0], light.effectiveColor[1],
        light.effectiveColor[2], geometry_light ? light.area : light.width,
        light.height, distant_light ? (opt.path_trace ? light.angle : 0.0f) : light.length,
        orientation,
        texture_or_shadow});
  }
  if (opt.stats) {
    std::cerr << "Vulkan descriptor lights: count=" << lights.size() / 16u
              << " geometry=" << geometry_lights << "\n";
    for (size_t li = 0; li < lights.size() / 16u; ++li) {
      const size_t lb = li * 16u;
      std::cerr << "  light " << li << ": type=" << lights[lb + 3u]
                << " radiance=" << lights[lb + 8u] << "," << lights[lb + 9u]
                << "," << lights[lb + 10u] << " dir=" << lights[lb + 4u] << ","
                << lights[lb + 5u] << "," << lights[lb + 6u]
                << " env_tex=" << lights[lb + 15u] << "\n";
      if (static_cast<int>(lights[lb + 3u]) ==
          static_cast<int>(lusdview::DrawLightCPU::Type::Geometry)) {
        std::cerr << "  first geometry light: tri=" << lights[lb + 7u]
                  << " area=" << lights[lb + 11u] << " radiance="
                  << lights[lb + 8u] << "," << lights[lb + 9u] << ","
                  << lights[lb + 10u] << "\n";
        break;
      }
    }
  }

  const int width = opt.width > 0 ? opt.width : 960;
  const int h = height > 0 ? height : 540;
  const light3d::Vec3 eye{camera.origin.x, camera.origin.y, camera.origin.z};
  const light3d::Vec3 fwd{camera.forward.x, camera.forward.y, camera.forward.z};
  const light3d::Vec3 up{camera.up.x, camera.up.y, camera.up.z};
  const light3d::Mat4 view = light3d::lookAt(eye, eye + fwd, up);
  const light3d::Mat4 proj = CameraProjectionZeroOne(camera,static_cast<float>(width)/static_cast<float>(h));
  const light3d::Mat4 inv_vp = (proj * view).inverse();
  lrt_vk_material_path_desc desc{};
  desc.vertices = geometry.flat_attrs.data();
  std::vector<float> shutter_matrices;
  if (splats) {
    const auto& data = splats->data;
    desc.gs_records = data.splats.data(); desc.gs_record_floats = data.splats.size();
    desc.gs_nodes = data.nodes.data(); desc.gs_node_words = data.nodes.size();
    desc.gs_chunks = data.chunks.data(); desc.gs_chunk_words = data.chunks.size();
    desc.gs_sh = data.shData.data(); desc.gs_sh_floats = data.shData.size();
    for (const auto& key : splats->cameras) {
      const light3d::Vec3 o{key.origin.x,key.origin.y,key.origin.z};
      const light3d::Vec3 d{key.forward.x,key.forward.y,key.forward.z};
      const light3d::Vec3 u{key.up.x,key.up.y,key.up.z};
      auto m = (CameraProjectionZeroOne(key, float(width) / float(h)) *
                light3d::lookAt(o, o + d, u)).inverse();
      shutter_matrices.insert(shutter_matrices.end(), m.m, m.m + 16);
    }
    desc.gs_camera_matrices = shutter_matrices.data();
    desc.gs_camera_count = uint32_t(splats->cameras.size());
  }
  desc.vertex_stride_floats = 10u;
  desc.nverts = static_cast<uint32_t>(geometry.flat_attrs.size() / 10u);
  desc.indices = geometry.flat_idx.data();
  // As on the CPU, the camera sees single-sided meshes only from the front.
  std::vector<uint32_t> triangle_materials = geometry.material_ids;
  for (size_t i = 0; i < triangle_materials.size(); ++i)
    if (geometry.single_sided[i]) triangle_materials[i] |= 0x80000000u;
  // Then the back material of each material.
  for (const lusdview::DrawMeshCPU &mesh : scene.meshes) {
    for (const lusdview::DrawSubmesh &sub : mesh.submeshes) {
      if (sub.materialId < 0 || sub.backfaceMaterialId < 0) continue;
      if (!desc.has_back_materials) {
        desc.has_back_materials = 1u;
        for (size_t i = 0; i < material_count; ++i)
          triangle_materials.push_back(uint32_t(i));
      }
      triangle_materials[geometry.material_ids.size() + size_t(sub.materialId)] =
          uint32_t(sub.backfaceMaterialId);
    }
  }
  desc.triangle_materials = triangle_materials.data();
  desc.ntris = geometry.ntris; desc.materials = materials.data();
  desc.nmaterials = static_cast<uint32_t>(material_count);
  desc.material_stride_floats = lusdview::kLightRtOpenPBRFloats;
  desc.graphs = graphs.data();
  desc.graph_stride_floats = lusdview::kRtMaterialGraphFloats;
  desc.texels = texels.empty() ? nullptr : texels.data();
  desc.ntexels = static_cast<uint32_t>(texels.size());
  desc.texture_descs = texture_descs.empty() ? nullptr : texture_descs.data();
  desc.ntextures = static_cast<uint32_t>(texture_descs.size() / 8u);
  desc.lights = lights.empty() ? nullptr : lights.data();
  if (!geometry.flat_ptex.empty()) {
    desc.ptex_tri = geometry.flat_ptex.data();
    desc.nptex_tri = static_cast<uint32_t>(geometry.flat_ptex.size());
  }
  if (opt.stats) {
    size_t ptex_textures = 0, valid_tris = 0;
    for (size_t i = 0; i < scene.textures.size(); ++i) {
      if (!scene.textures[i].isPtex) continue;
      ++ptex_textures;
      std::cerr << "  ptex texture " << i << ": atlas "
                << scene.textures[i].image.width << "x"
                << scene.textures[i].image.height << " faces="
                << scene.textures[i].ptexFaces << " rectTexelOffset="
                << scene.textures[i].ptexRectTexelOffset << "\n";
    }
    for (uint32_t ref : geometry.flat_ptex)
      if (ref != kPtexTriInvalid) ++valid_tris;
    std::cerr << "Vulkan ptex: textures=" << ptex_textures
              << " triangles_with_face=" << valid_tris << "/" << geometry.ntris
              << "\n";
  }
  desc.nlights = static_cast<uint32_t>(lights.size() / 16u);
  std::memcpy(desc.inv_view_proj, inv_vp.m, sizeof(desc.inv_view_proj));
  desc.camera[0] = camera.origin.x; desc.camera[1] = camera.origin.y;
  desc.camera[2] = camera.origin.z; desc.clear_color[0] = opt.bg.x;
  float maxCameraVertexDistance2 = 0.0f;
  for (size_t vertex = 0; vertex < desc.nverts; ++vertex) {
    const float dx = geometry.flat_attrs[vertex * 10u] - camera.origin.x;
    const float dy = geometry.flat_attrs[vertex * 10u + 1u] - camera.origin.y;
    const float dz = geometry.flat_attrs[vertex * 10u + 2u] - camera.origin.z;
    maxCameraVertexDistance2 = std::max(
        maxCameraVertexDistance2, dx * dx + dy * dy + dz * dz);
  }
  const float maxCameraVertexDistance = std::sqrt(maxCameraVertexDistance2);
  const float nearDistance = std::max(camera.znear, 1.0e-4f);
  const float tanHalfY = std::tan(0.5f * camera.yfov);
  const float tanHalfX = tanHalfY * static_cast<float>(width) /
                         static_cast<float>(h);
  const float nearPlaneOffset = camera.ortho ? nearDistance :
      nearDistance * std::sqrt(1.0f + tanHalfX * tanHalfX +
                               tanHalfY * tanHalfY);
  // Two camera-to-vertex radii conservatively bound any segment between
  // points inside the scene bounds, including secondary and shadow rays.
  desc.scene_ray_limit = 2.0f * maxCameraVertexDistance +
      nearPlaneOffset +
      std::max(1.0e-3f, maxCameraVertexDistance * 1.0e-5f);
  desc.orthographic_camera = camera.ortho ? 1u : 0u;
  desc.clear_color[1] = opt.bg.y; desc.clear_color[2] = opt.bg.z;
  desc.exposure = opt.exposure; desc.width = static_cast<uint32_t>(width);
  const bool linear_output = !opt.linear_output.empty();
  const bool linear_dispatch = opt.path_trace && opt.rt_debug_aov == 0;
  desc.display_transform = linear_dispatch ? 2u : opt.srgb_display_transform ? 1u : 0u;
  const bool linear_exr = splats && opt.output.size() >= 4 &&
                          opt.output.substr(opt.output.size() - 4) == ".exr";
  if (linear_exr) desc.display_transform = 2u;
  desc.scene_frame = std::isfinite(opt.timecode)
                         ? static_cast<float>(opt.timecode) : 0.0f;
  desc.scene_time = desc.scene_frame / 24.0f;
  desc.height = static_cast<uint32_t>(h);
  desc.samples = opt.path_trace && opt.path_trace_samples > 0
                     ? opt.path_trace_samples : static_cast<uint32_t>(std::max(1, opt.samples));
  desc.max_depth = opt.path_trace ? opt.path_trace_max_depth : 1u;
  desc.rr_depth = opt.path_trace_rr_depth; desc.seed = opt.path_trace_seed;
  desc.debug_aov = opt.rt_debug_aov;
  std::vector<float> rgba(static_cast<size_t>(width) * static_cast<size_t>(h) * 4u);
  lrt_result err = LRT_RESULT_OK;
  if (lrt_vk_rtx_scene_render_materialx_path(vk, rtx, &desc, rgba.data(), &err) != 0) {
    std::cerr << "Vulkan MaterialX/path dispatch failed (" << int(err) << "): "
              << lrt_vk_engine_last_error(vk) << "\n";
    return false;
  }
  if (linear_dispatch && linear_output &&
      !WriteLinearPathImage(opt.linear_output, rgba, width, h)) return false;
  if (linear_dispatch && !linear_exr) {
    for (size_t i = 0; i < rgba.size(); ++i) {
      if (i % 4 == 3) continue;
      const float x = std::max(0.0f, rgba[i]);
      if (opt.srgb_display_transform) {
        rgba[i] = x <= 0.0031308f ? x * 12.92f
                                 : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
      } else {
        const float exposed = x * std::exp2(opt.exposure);
        const float mapped = (exposed * (2.51f * exposed + 0.03f)) /
                             (exposed * (2.43f * exposed + 0.59f) + 0.14f);
        rgba[i] = std::pow(std::clamp(mapped, 0.0f, 1.0f), 1.0f / 2.2f);
      }
    }
  }
  // -vkDumpF32 <file>: raw float RGBA (int32 w, int32 h, then w*h*4 floats)
  // before 8-bit conversion, so debug AOVs can carry exact values (ids, linear
  // colour) for verification oracles.
  if (!opt.vk_dump_f32.empty()) {
    if (std::FILE *f = std::fopen(opt.vk_dump_f32.c_str(), "wb")) {
      const int32_t dims[2] = {int32_t(width), int32_t(h)};
      std::fwrite(dims, sizeof(dims[0]), 2, f);
      std::fwrite(rgba.data(), sizeof(float), rgba.size(), f);
      std::fclose(f);
    }
  }
  lightusd::Image out;
  out.width = width; out.height = h; out.channels = 4; out.bpp = 8;
  if (linear_exr) {
    out.bpp = 32;
    out.format = lightusd::Image::PixelFormat::Float;
    out.data.resize(rgba.size() * sizeof(float));
    std::memcpy(out.data.data(), rgba.data(), out.data.size());
  } else {
    out.data.resize(rgba.size());
    for (size_t i = 0; i < rgba.size(); ++i)
      out.data[i] = static_cast<uint8_t>(std::lround(
          std::max(0.0f, std::min(1.0f, rgba[i])) * 255.0f));
  }
  lightusd::image::WriteOption write_opt;
  write_opt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto written = lightusd::image::WriteImageToFile(opt.output, out, write_opt);
  if (!written) {
    std::cerr << "Failed to write Vulkan MaterialX/path image: "
              << written.error() << "\n";
    return false;
  }
  if (opt.stats) {
    std::cerr << "triangles: " << geometry.ntris << "\n";
  }
  if (splats) std::cerr << "Vulkan Cycles mixed path: " << splats->data.splatCount << " splats\n";
  std::cerr << "backend: LightRT VK (ray_query, descriptor MaterialX, "
            << (opt.path_trace ? "production path" : "OpenPBR preview")
            << ", samples=" << desc.samples << ")\n";
  return true;
}

bool RunVulkanLightRTChunked(
    const Options &opt, const std::vector<Vec3> &base_colors,
    std::vector<RTPreviewStats::MeshGeometry> &geos,
    const std::vector<ResolvedMat>& materials, const std::vector<Texture>& textures,
    const CameraFrame &camera, int height, size_t chunk_limit) {
  lrt_vk_engine_options vopts;
  std::memset(&vopts, 0, sizeof(vopts));
  vopts.device_index = opt.vulkan_device;
  vopts.prefer_discrete = 1;
  vopts.want_ray_tracing = opt.vulkan_rt;
  lrt_result vkerr = LRT_RESULT_OK;
  lrt_vk_engine *vk = lrt_vk_engine_create(&vopts, &vkerr);
  if (!vk) {
    std::cerr << "Failed to create LightRT Vulkan engine for mesh chunks (err="
              << int(vkerr) << ").\n";
    return false;
  }
  const uint32_t caps = lrt_vk_engine_caps(vk);
  bool use_hw_rt = (caps & LRT_VK_CAP_RAY_QUERY) != 0 && opt.vulkan_rt;
  std::cerr << "Vulkan device: " << lrt_vk_engine_device_name(vk) << " ("
            << (lrt_vk_device_local_bytes(1) >> 20)
            << " MiB device-local), mesh chunks=" << chunk_limit << " tris\n";
  if (!use_hw_rt) {
    // Compute trace: the backend-neutral chunked runner (shared with D3D).
    GpuComputeTracer tracer;
    tracer.name = "Vulkan";
    tracer.backend_label = "LightRT VK";
    tracer.trace = [vk](const lrt_tri_scene *scene, const std::vector<lrt_ray> &rays,
                        std::vector<lrt_hit> *hits, std::string *error) {
      lrt_result rc = LRT_RESULT_OK;
      if (lrt_vk_trace_scene(vk, scene, rays.data(), uint32_t(rays.size()), hits->data(),
                             &rc) >= 0)
        return true;
      *error = std::string(lrt_vk_engine_last_error(vk)) + " (err=" +
               std::to_string(int(rc)) + ")";
      return false;
    };
    const bool ok = RunGpuComputeChunked(opt, base_colors, geos, materials, textures,
                                         camera, height, chunk_limit, tracer);
    lrt_vk_engine_destroy(vk);
    return ok;
  }
  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height > 0 ? height : 540;
  const int spp = std::max(1, opt.samples);
  size_t nrays = 0;
  if (!ValidateGpuFrameSize(w, h, spp, "Vulkan", &nrays)) {
    lrt_vk_engine_destroy(vk);
    return false;
  }
  std::vector<lrt_ray> rays;
  GenerateCameraRays(camera, w, h, spp, &rays);
  std::vector<lrt_hit> hits(nrays), chunk_hits(nrays);
  for (lrt_hit &hit : hits) {
    hit.t = std::numeric_limits<float>::max();
    hit.u = hit.v = 0.0f;
    hit.prim_id = LRT_TRI_NO_HIT;
  }
  // Retain only triangles visible to primary rays for Ptex differentials.
  // Diagnostic continuation separately retains complete chunks below.
  std::unordered_map<uint32_t, std::array<Vec3, 3>> ptex_positions;
  GpuTriScene shade;
  struct DiagnosticChunk {
    struct CpuSceneDeleter {
      void operator()(GpuTriScene* scene) const {
        if (!scene) return;
        if (scene->scene) lrt_tri_scene_free(scene->scene);
        delete scene;
      }
    };
    uint32_t first{0};
    uint32_t count{0};
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    std::unique_ptr<GpuTriScene, CpuSceneDeleter> cpu_scene;
  };
  std::vector<DiagnosticChunk> diagnostic_chunks;
  const size_t total_triangles = GpuSceneTriangleCount(geos);
  const bool opacity_continuation = GpuNeedsOpacityContinuation(opt, materials);
  if (!ValidateGpuTriangleCount(total_triangles, "Vulkan")) {
    lrt_vk_engine_destroy(vk);
    return false;
  }
  shade.ntris = static_cast<uint32_t>(total_triangles);
  size_t mesh = 0, tri = 0, global_first = 0, chunk_count = 0;
  double flatten_s = 0.0, trace_s = 0.0, as_s = 0.0;
  bool used_hw_rt = false, fell_back = false;
  const bool force_vkr_fallback = opt.force_vkr_fallback;
  while (mesh < geos.size()) {
    std::vector<Vec3> chunk_colors;
    std::vector<RTPreviewStats::MeshGeometry> chunk_geos;
    size_t chunk_tris = 0;
    if (!BuildGpuTriChunk(base_colors, geos, chunk_limit, &mesh, &tri,
                           &chunk_colors, &chunk_geos, &chunk_tris)) {
      lrt_vk_engine_destroy(vk);
      return false;
    }
    GpuTriScene scene;
    auto t0 = std::chrono::steady_clock::now();
    bool built = BuildGpuTriScene(chunk_colors, chunk_geos, opt.threads, false,
                                  &scene, opt.quality);
    if (built) {
      DropBackFaces(opt, camera, &scene);
      built = use_hw_rt || BuildGpuCpuScene(opt.threads, &scene, opt.quality);
    }
    if (!built) {
      lrt_vk_engine_destroy(vk);
      return false;
    }
    flatten_s += SecsSince(t0);
    shade.base_colors.insert(shade.base_colors.end(), scene.base_colors.begin(),
                             scene.base_colors.end());
    shade.normals.insert(shade.normals.end(), scene.normals.begin(),
                         scene.normals.end());
    AppendGpuSmoothNormals(scene, &shade, global_first);
    if(opt.aov==CaptureAov::Color && (opt.diagnostic_emission || opacity_continuation || opt.gpu_shade!=Options::GpuShadeMode::Cpu)) {
      shade.material_ids.insert(shade.material_ids.end(),scene.material_ids.begin(),scene.material_ids.end());
      shade.tri_uvs.insert(shade.tri_uvs.end(),scene.tri_uvs.begin(),scene.tri_uvs.end());
      if (!scene.flat_ptex.empty() || !shade.flat_ptex.empty()) {
        // Keep the Ptex references in global triangle order across chunks.
        shade.flat_ptex.resize(global_first, kPtexTriInvalid);
        if (scene.flat_ptex.empty()) {
          shade.flat_ptex.insert(shade.flat_ptex.end(), scene.ntris, kPtexTriInvalid);
        } else {
          shade.flat_ptex.insert(shade.flat_ptex.end(), scene.flat_ptex.begin(),
                                 scene.flat_ptex.end());
        }
      }
    }
    std::fill(chunk_hits.begin(), chunk_hits.end(), lrt_hit{});
    for (lrt_hit &hit : chunk_hits) {
      hit.t = std::numeric_limits<float>::max();
      hit.prim_id = LRT_TRI_NO_HIT;
    }
    lrt_result trace_err = LRT_RESULT_OK;
    int traced = -1;
    if (use_hw_rt) {
      auto as_t0 = std::chrono::steady_clock::now();
      lrt_vk_rtx_scene *rtx = lrt_vk_rtx_scene_build_indexed(
          vk, scene.flat_verts.data(), uint32_t(scene.flat_verts.size() / 3u),
          scene.flat_idx.data(), scene.ntris, &trace_err);
      as_s += SecsSince(as_t0);
      if (rtx) {
        auto trace_t0 = std::chrono::steady_clock::now();
        if (!force_vkr_fallback)
          traced = lrt_vk_rtx_scene_trace(vk, rtx, rays.data(), uint32_t(nrays),
                                          chunk_hits.data(), &trace_err);
        else
          trace_err = LRT_RESULT_UNSUPPORTED;
        lrt_vk_rtx_scene_free(vk, rtx);
        trace_s += SecsSince(trace_t0);
      }
      if (traced < 0) {
        if (trace_err != LRT_RESULT_UNSUPPORTED) {
          std::cerr << "Vulkan mesh chunk ray-query failed (err="
                    << int(trace_err) << "); refusing failed-context fallback.\n";
          if (scene.scene) lrt_tri_scene_free(scene.scene);
          lrt_vk_engine_destroy(vk);
          return false;
        }
        std::cerr << "Vulkan mesh chunk ray-query failed at [" << global_first
                  << ", " << (global_first + chunk_tris)
                  << "]; switching remaining chunks to compute trace.\n";
        use_hw_rt = false;
        fell_back = true;
        if (!BuildGpuCpuScene(opt.threads, &scene, opt.quality)) {
          lrt_vk_engine_destroy(vk);
          return false;
        }
      } else {
        used_hw_rt = true;
      }
    }
    if (!use_hw_rt) {
      auto trace_t0 = std::chrono::steady_clock::now();
      traced = lrt_vk_trace_scene(vk, scene.scene, rays.data(), uint32_t(nrays),
                                  chunk_hits.data(), &trace_err);
      trace_s += SecsSince(trace_t0);
    }
    if (traced < 0) {
      std::cerr << "Vulkan mesh chunk trace failed [" << global_first << ", "
                << (global_first + chunk_tris) << "] (err=" << int(trace_err)
                << "): " << lrt_vk_engine_last_error(vk) << "\n";
      if (scene.scene) lrt_tri_scene_free(scene.scene);
      lrt_vk_engine_destroy(vk);
      return false;
    }
    std::unordered_set<uint32_t> visible_ptex;
    for (size_t i = 0; i < nrays; ++i) {
      if (chunk_hits[i].prim_id != LRT_TRI_NO_HIT &&
          chunk_hits[i].t < hits[i].t) {
        hits[i] = chunk_hits[i];
        hits[i].prim_id += static_cast<uint32_t>(global_first);
        const uint32_t local = chunk_hits[i].prim_id;
        if (!opt.diagnostic_emission && local < scene.flat_ptex.size() &&
            scene.flat_ptex[local] != kPtexTriInvalid &&
            ptex_positions.find(hits[i].prim_id) == ptex_positions.end()) {
          std::array<Vec3, 3> positions;
          for (size_t corner = 0; corner < 3; ++corner) {
            const size_t vertex = size_t(scene.flat_idx[size_t(local) * 3u + corner]) * 3u;
            positions[corner] = {scene.flat_verts[vertex], scene.flat_verts[vertex + 1u],
                                 scene.flat_verts[vertex + 2u]};
          }
          ptex_positions.emplace(hits[i].prim_id, positions);
        }
      }
      if (ptex_positions.find(hits[i].prim_id) != ptex_positions.end())
        visible_ptex.insert(hits[i].prim_id);
    }
    for (auto it = ptex_positions.begin(); it != ptex_positions.end();) {
      if (!visible_ptex.count(it->first)) it = ptex_positions.erase(it);
      else ++it;
    }
    const bool retain_cpu_scene =
        (opt.diagnostic_emission || opacity_continuation) && !use_hw_rt;
    if (scene.scene && !retain_cpu_scene) lrt_tri_scene_free(scene.scene);
    if (opt.diagnostic_emission || opacity_continuation) {
      // Keep only CPU indexed positions for bounded continuation rebuilds and
      // texture footprints. GPU acceleration structures stay chunk-resident.
      DiagnosticChunk retained;
      retained.first = static_cast<uint32_t>(global_first);
      retained.count = scene.ntris;
      retained.positions = std::move(scene.flat_verts);
      retained.indices = std::move(scene.flat_idx);
      if (!use_hw_rt) {
        retained.cpu_scene.reset(new GpuTriScene(std::move(scene)));
      }
      diagnostic_chunks.push_back(std::move(retained));
    }
    global_first += chunk_tris;
    ++chunk_count;
  }
  const bool shade_materials=opt.diagnostic_emission || opacity_continuation || opt.gpu_shade!=Options::GpuShadeMode::Cpu;
  GpuTraceContinuation continuation;
  GpuTrianglePositions triangle_positions;
  if (!ptex_positions.empty()) {
    triangle_positions = [&ptex_positions](uint32_t id, Vec3* positions) {
      auto it = ptex_positions.find(id);
      if (it == ptex_positions.end()) return false;
      std::copy(it->second.begin(), it->second.end(), positions);
      return true;
    };
  }
  if (opt.diagnostic_emission || opacity_continuation) {
    triangle_positions = [&diagnostic_chunks](uint32_t id, Vec3* positions) {
      auto end = std::upper_bound(
          diagnostic_chunks.begin(), diagnostic_chunks.end(), id,
          [](uint32_t value, const DiagnosticChunk& chunk) {
            return value < chunk.first;
          });
      if (end == diagnostic_chunks.begin()) return false;
      const auto& chunk = *--end;
      const size_t local = size_t(id - chunk.first);
      if (local >= chunk.count || local * 3u + 2u >= chunk.indices.size())
        return false;
      for (size_t corner = 0; corner < 3; ++corner) {
        const size_t vertex = size_t(chunk.indices[local * 3u + corner]) * 3u;
        if (vertex + 2u >= chunk.positions.size()) return false;
        positions[corner] = {chunk.positions[vertex], chunk.positions[vertex + 1u],
                             chunk.positions[vertex + 2u]};
      }
      return true;
    };
    if (use_hw_rt) {
      continuation = [vk, &diagnostic_chunks](const std::vector<lrt_ray>& secondary,
                                              std::vector<lrt_hit>* secondary_hits) {
        lrt_hit missing{};
        missing.t = std::numeric_limits<float>::max();
        missing.prim_id = LRT_TRI_NO_HIT;
        secondary_hits->assign(secondary.size(), missing);
        std::vector<lrt_hit> local_hits(secondary.size(), missing);
        for (const auto& chunk : diagnostic_chunks) {
          lrt_result error = LRT_RESULT_OK;
          auto* rtx = lrt_vk_rtx_scene_build_indexed(
              vk, chunk.positions.data(), uint32_t(chunk.positions.size() / 3u),
              chunk.indices.data(), chunk.count, &error);
          if (!rtx) {
            std::cerr << "Vulkan diagnostic chunk continuation build failed: "
                      << int(error) << "\n";
            return false;
          }
          std::fill(local_hits.begin(), local_hits.end(), missing);
          const int traced = lrt_vk_rtx_scene_trace(
              vk, rtx, secondary.data(), uint32_t(secondary.size()),
              local_hits.data(), &error);
          lrt_vk_rtx_scene_free(vk, rtx);
          if (traced < 0) {
            std::cerr << "Vulkan diagnostic chunk continuation trace failed: "
                      << int(error) << "\n";
            return false;
          }
          for (size_t ray = 0; ray < secondary.size(); ++ray) {
            const auto& hit = local_hits[ray];
            if (hit.prim_id != LRT_TRI_NO_HIT &&
                hit.t < (*secondary_hits)[ray].t) {
              if (hit.prim_id >= chunk.count) return false;
              (*secondary_hits)[ray] = hit;
              (*secondary_hits)[ray].prim_id += chunk.first;
            }
          }
        }
        return true;
      };
    } else {
      continuation = [vk, &diagnostic_chunks](const std::vector<lrt_ray>& secondary,
                                              std::vector<lrt_hit>* secondary_hits) {
        lrt_hit missing{};
        missing.t = std::numeric_limits<float>::max();
        missing.prim_id = LRT_TRI_NO_HIT;
        secondary_hits->assign(secondary.size(), missing);
        std::vector<lrt_hit> local_hits(secondary.size(), missing);
        for (const auto& chunk : diagnostic_chunks) {
          if (!chunk.cpu_scene || !chunk.cpu_scene->scene) return false;
          lrt_result error = LRT_RESULT_OK;
          std::fill(local_hits.begin(), local_hits.end(), missing);
          const int traced = lrt_vk_trace_scene(
              vk, chunk.cpu_scene->scene, secondary.data(),
              uint32_t(secondary.size()), local_hits.data(), &error);
          if (traced < 0) {
            std::cerr << "Vulkan compute chunk continuation failed: "
                      << int(error) << "\n";
            return false;
          }
          for (size_t ray = 0; ray < secondary.size(); ++ray) {
            const auto& hit = local_hits[ray];
            if (hit.prim_id != LRT_TRI_NO_HIT && hit.t < (*secondary_hits)[ray].t) {
              if (hit.prim_id >= chunk.count) return false;
              (*secondary_hits)[ray] = hit;
              (*secondary_hits)[ray].prim_id += chunk.first;
            }
          }
        }
        return true;
      };
    }
  }
  const bool ok = ShadeAndWriteImage(opt, shade, rays, hits, w, h, spp,
      shade_materials?&materials:nullptr,shade_materials?&textures:nullptr,
      continuation, triangle_positions);
  if (opt.stats) {
    std::cerr << "[gpu-stats] mesh chunks " << chunk_count
              << ", flatten+bvh " << flatten_s << " s, as-build " << as_s
              << " s, trace " << trace_s << " s\n";
  }
  if (ok) {
    std::cerr << "triangles: " << shade.ntris << " (" << geos.size()
              << " meshes, " << chunk_count << " GPU chunks)\n";
    std::cerr << "backend: LightRT VK ("
              << (used_hw_rt ? "ray_query" : "compute trace")
              << (fell_back ? ", ray-query fallback" : "") << ")\n";
  }
  lrt_vk_engine_destroy(vk);
  return ok;
}

}  // namespace

bool RunVulkanLightRT(const Options &opt, const std::vector<Vec3> &base_colors,
                      std::vector<RTPreviewStats::MeshGeometry> &geos,
                      const std::vector<ResolvedMat> &materials,
                      const std::vector<Texture> &textures,
                      const LightCache &lights,
                      const CameraFrame &camera, int height, MixedGsplatFrame* splats) {
  const size_t total_triangles = GpuSceneTriangleCount(geos);
  const bool opacity_continuation = GpuNeedsOpacityContinuation(opt, materials);
  const size_t chunk_limit = opt.gpu_triangle_chunk;
  const bool want_material_path =
      opt.aov == CaptureAov::Color && !opt.diagnostic_emission &&
      opt.gpu_shade != Options::GpuShadeMode::Cpu && opt.vulkan_rt;
  // An explicit -gpuTriangleChunk is an operator/test request to
  // exercise the chunked path and must win over the material-path preference.
  const bool chunk_forced = opt.gpu_triangle_chunk_explicit;
  if (total_triangles > chunk_limit && !opt.path_trace &&
      !(want_material_path && !chunk_forced &&
        total_triangles <= opt.gpu_material_path_triangles)) {
    return RunVulkanLightRTChunked(opt, base_colors, geos, materials, textures, camera, height,
                                   chunk_limit);
  }
  // Create the Vulkan engine first: whether the device traces via hardware ray
  // query decides if the CPU BVH is needed at all (the -vkr AS is GPU-built
  // from the indexed mesh, so the CPU build would be pure waste there).
  lrt_vk_engine_options vopts;
  std::memset(&vopts, 0, sizeof(vopts));
  vopts.device_index = opt.vulkan_device;
  vopts.prefer_discrete = 1;
  vopts.want_ray_tracing = opt.vulkan_rt;
  lrt_result vkerr = LRT_RESULT_OK;
  lrt_vk_engine *vk = lrt_vk_engine_create(&vopts, &vkerr);
  if (!vk) {
    std::cerr << "Failed to create LightRT Vulkan engine (err=" << int(vkerr) << ").\n";
    return false;
  }

  uint32_t vk_caps = lrt_vk_engine_caps(vk);
  bool has_rt = (vk_caps & LRT_VK_CAP_RAY_QUERY) != 0;
  const bool use_hw_rt = has_rt && opt.vulkan_rt;
  std::cerr << "Vulkan device: " << lrt_vk_engine_device_name(vk) << " ("
            << (lrt_vk_device_local_bytes(1) >> 20) << " MiB device-local)\n";
  std::cerr << "Vulkan caps: compute=1"
            << ((vk_caps & LRT_VK_CAP_BUFFER_ADDRESS) ? " buf_addr" : "")
            << ((vk_caps & LRT_VK_CAP_ACCEL_STRUCT) ? " accel" : "")
            << ((vk_caps & LRT_VK_CAP_RAY_QUERY) ? " ray_query" : "")
            << "\n";

  lusdview::DrawScene shared_scene;
  const bool have_shared_scene = BuildSharedDrawScene(
      base_colors, geos, materials, textures, lights, opt.input, &shared_scene,
      GpuTextureTarget::NativeVulkan);
  if (have_shared_scene && opt.displace && opt.displace_scale != 0.0f) {
    const size_t count = std::min(geos.size(), shared_scene.meshes.size());
    for (size_t i = 0; i < count; ++i) {
      std::vector<lusdview::DrawVertex> displaced;
      if (!lusdview::BakeDisplacedVertices(
              shared_scene, shared_scene.meshes[i], opt.displace_scale,
              &displaced) || displaced.size() * 3u != geos[i].positions.size()) {
        continue;
      }
      geos[i].normals.resize(displaced.size() * 3u);
      for (size_t v = 0; v < displaced.size(); ++v) {
        geos[i].positions[v * 3u + 0u] = displaced[v].px;
        geos[i].positions[v * 3u + 1u] = displaced[v].py;
        geos[i].positions[v * 3u + 2u] = displaced[v].pz;
        geos[i].normals[v * 3u + 0u] = displaced[v].nx;
        geos[i].normals[v * 3u + 1u] = displaced[v].ny;
        geos[i].normals[v * 3u + 2u] = displaced[v].nz;
      }
    }
  }
  if (splats && (!use_hw_rt || !have_shared_scene || opt.force_vkr_fallback ||
                 opt.gpu_shade == Options::GpuShadeMode::Cpu ||
                 opt.aov != CaptureAov::Color || opt.diagnostic_emission)) {
    std::cerr << "Vulkan mixed Cycles path requires colour output and the descriptor ray-query pipeline.\n";
    lrt_vk_engine_destroy(vk);
    return false;
  }
  GpuTriScene s;
  auto t0 = std::chrono::steady_clock::now();
  // The descriptor path culls in its shader: its bounced rays see both sides.
  const bool material_path =
      use_hw_rt && opt.aov == CaptureAov::Color && !opt.diagnostic_emission &&
      !opt.force_vkr_fallback && have_shared_scene &&
      opt.gpu_shade != Options::GpuShadeMode::Cpu;
  bool built = BuildGpuTriScene(base_colors, geos, opt.threads, false, &s,
                                opt.quality);
  if (built) {
    if (!material_path) DropBackFaces(opt, camera, &s);
    built = use_hw_rt || BuildGpuCpuScene(opt.threads, &s, opt.quality);
  }
  if (!built) {
    lrt_vk_engine_destroy(vk);
    return false;
  }
  const double flatten_s = SecsSince(t0);
  for (RTPreviewStats::MeshGeometry &geo : geos) {
    std::vector<float>().swap(geo.positions);
    std::vector<float>().swap(geo.normals);
    std::vector<float>().swap(geo.uvs);
    std::vector<uint32_t>().swap(geo.indices);
  }

  // Generate every primary ray and trace the whole frame in ONE batched GPU
  // dispatch (the -vkr ray-query AS is built once, not per pixel).
  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height;
  const int spp = std::max(1, opt.samples);
  size_t nrays = 0;
  if (!ValidateGpuFrameSize(w, h, splats ? 1 : spp, "Vulkan", &nrays)) {
    if (s.scene) lrt_tri_scene_free(s.scene);
    lrt_vk_engine_destroy(vk);
    return false;
  }
  const uint32_t ray_count = uint32_t(nrays);
  std::vector<lrt_ray> rays;
  std::vector<lrt_hit> hits;
  // The mixed descriptor shader generates its own stochastic camera rays.
  if (!splats) {
    GenerateCameraRays(camera, w, h, spp, &rays);
    hits.resize(nrays);
  }
  lrt_result trerr = LRT_RESULT_OK;
  int traced = -1;
  double as_build_s = 0.0, trace_s = 0.0;
  bool used_hw_rt = false;
  bool ray_query_fallback = false;
  lrt_vk_rtx_scene* continuation_rtx = nullptr;
  const bool force_vkr_fallback = opt.force_vkr_fallback;
  if (use_hw_rt) {
    // Build the ray-query acceleration structure directly from the indexed mesh
    // (the GPU builds a VK_INDEX_TYPE_UINT32 BLAS, so no de-indexing needed);
    // primitiveIndex == triangle build order == caller index, matching the
    // CPU/compute paths. Build once, trace the whole frame, free.
    uint32_t nverts = uint32_t(s.flat_verts.size() / 3u);
    t0 = std::chrono::steady_clock::now();
    lrt_vk_rtx_scene *rtx = lrt_vk_rtx_scene_build_indexed(
        vk, s.flat_verts.data(), nverts, s.flat_idx.data(), s.ntris, &trerr);
    as_build_s = SecsSince(t0);
    if (!rtx && splats) {
      std::cerr << "Vulkan mixed Cycles ray-query scene build failed.\n";
      if (s.scene) lrt_tri_scene_free(s.scene);
      lrt_vk_engine_destroy(vk);
      return false;
    }
    if (rtx) {
      if (material_path) {
        const bool material_path_ok =
            RunMaterialXPath(vk, rtx, opt, s, shared_scene, camera, height, splats);
        if (material_path_ok) {
          ReportGpuMaterialGraphs(materials, shared_scene);
          lrt_vk_rtx_scene_free(vk, rtx);
          if (s.scene) lrt_tri_scene_free(s.scene);
          lrt_vk_engine_destroy(vk);
          return true;
        }
        if (opt.path_trace) {
          lrt_vk_rtx_scene_free(vk, rtx);
          if (s.scene) lrt_tri_scene_free(s.scene);
          lrt_vk_engine_destroy(vk);
          return false;
        }
        std::cerr << "Vulkan descriptor material preview failed; falling back "
                     "to hit readback shading.\n";
        lrt_vk_rtx_scene_free(vk, rtx);
        DropBackFaces(opt, camera, &s);
        rtx = lrt_vk_rtx_scene_build_indexed(vk, s.flat_verts.data(), nverts,
                                             s.flat_idx.data(), s.ntris, &trerr);
      }
    }
    if (rtx) {
      t0 = std::chrono::steady_clock::now();
      if (force_vkr_fallback) {
        trerr = LRT_RESULT_UNSUPPORTED;
      } else {
        traced = lrt_vk_rtx_scene_trace(vk, rtx, rays.data(), ray_count,
                                        hits.data(), &trerr);
      }
      trace_s = SecsSince(t0);
      if (traced >= 0 && (opt.diagnostic_emission || opacity_continuation)) continuation_rtx = rtx;
      else lrt_vk_rtx_scene_free(vk, rtx);
    }
    if (traced >= 0) {
      used_hw_rt = true;
    } else {
      // Allocation/device errors can leave the context unusable. Submitting a
      // compute fallback on that same context hides the original failure and
      // has crashed software ICDs. Only unsupported tracing is recoverable.
      if (trerr != LRT_RESULT_UNSUPPORTED) {
        std::cerr << "Vulkan ray-query failed (rc=" << trerr
                  << "); refusing further work on the failed context.\n";
        if (s.scene) lrt_tri_scene_free(s.scene);
        lrt_vk_engine_destroy(vk);
        return false;
      }
      std::cerr << "Vulkan ray-query trace failed (rc=" << trerr
                << "); falling back to compute trace.\n";
      t0 = std::chrono::steady_clock::now();
      DropBackFaces(opt, camera, &s);
      if (!BuildGpuCpuScene(opt.threads, &s, opt.quality)) {
        lrt_vk_engine_destroy(vk);
        return false;
      }
      trerr = LRT_RESULT_OK;
      traced = lrt_vk_trace_scene(vk, s.scene, rays.data(), ray_count,
                                  hits.data(), &trerr);
      trace_s = SecsSince(t0);
      ray_query_fallback = traced >= 0;
    }
  } else {
    t0 = std::chrono::steady_clock::now();
    traced = lrt_vk_trace_scene(vk, s.scene, rays.data(), ray_count,
                                hits.data(), &trerr);
    trace_s = SecsSince(t0);
  }
  if (traced < 0) {
    std::cerr << "Vulkan trace failed (rc=" << trerr << ").\n";
    if (s.scene) lrt_tri_scene_free(s.scene);
    lrt_vk_engine_destroy(vk);
    return false;
  }

  t0 = std::chrono::steady_clock::now();
  const bool preview_shade =
      opt.diagnostic_emission || opacity_continuation || opt.gpu_shade != Options::GpuShadeMode::Cpu;
  GpuTraceContinuation continuation;
  if (opt.diagnostic_emission || opacity_continuation) {
    continuation = [vk, continuation_rtx, &s](const std::vector<lrt_ray>& secondary,
                                            std::vector<lrt_hit>* secondary_hits) {
      lrt_result error = LRT_RESULT_OK;
      const int result = continuation_rtx
          ? lrt_vk_rtx_scene_trace(vk, continuation_rtx, secondary.data(),
                                  uint32_t(secondary.size()), secondary_hits->data(), &error)
          : lrt_vk_trace_scene(vk, s.scene, secondary.data(),
                               uint32_t(secondary.size()), secondary_hits->data(), &error);
      if (result < 0) std::cerr << "Vulkan emissive continuation trace failed: " << int(error) << "\n";
      return result >= 0;
    };
  }
  bool ok = ShadeAndWriteImage(opt, s, rays, hits, w, h, spp,
                               preview_shade ? &materials : nullptr,
                               preview_shade ? &textures : nullptr, continuation);
  if (opt.stats) {
    std::cerr << "[gpu-stats] flatten+bvh " << flatten_s << " s, ";
    if (use_hw_rt) std::cerr << "as-build " << as_build_s << " s, ";
    std::cerr << "trace " << trace_s << " s, shade+write " << SecsSince(t0)
              << " s\n";  // compute-path trace includes the BVH upload
  }
  if (ok) {
    std::cerr << "triangles: " << s.ntris << " (" << geos.size() << " meshes)\n";
    std::cerr << "backend: LightRT VK (";
    if (used_hw_rt) {
      std::cerr << "ray_query, indexed Vulkan AS, CPU BVH skipped";
    } else if (ray_query_fallback) {
      std::cerr << "compute trace, ray_query fallback";
    } else {
      std::cerr << "compute trace";
    }
    std::cerr << ", " << (preview_shade ? "OpenPBR preview" : "CPU flat")
              << ")\n";
  }
  if (s.scene) lrt_tri_scene_free(s.scene);
  if (continuation_rtx) lrt_vk_rtx_scene_free(vk, continuation_rtx);
  lrt_vk_engine_destroy(vk);
  return ok;
}

bool RunVulkanGaussianLightRT(const Options &opt, DirectScene *direct,
                              const CameraFrame &camera, int height) {
  if (!direct || direct->ellipse_chunks.empty())
    return false;
  lrt_vk_engine_options vopts;
  std::memset(&vopts, 0, sizeof(vopts));
  vopts.device_index = opt.vulkan_device;
  vopts.prefer_discrete = 1;
  lrt_result err = LRT_RESULT_OK;
  lrt_vk_engine *vk = lrt_vk_engine_create(&vopts, &err);
  if (!vk) {
    std::cerr << "Failed to create LightRT Vulkan Gaussian engine (err="
              << int(err) << ").\n";
    return false;
  }
  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height > 0 ? height : 540;
  const int spp = std::max(1, opt.samples);
  size_t nrays = 0;
  if (!ValidateGpuFrameSize(w, h, spp, "Vulkan Gaussian", &nrays)) {
    lrt_vk_engine_destroy(vk);
    return false;
  }
  std::vector<lrt_ray> rays;
  GenerateCameraRays(camera, w, h, spp, &rays);
  std::vector<lrt_hit> hits(nrays);
  for (lrt_hit &hit : hits) {
    hit.t = std::numeric_limits<float>::max();
    hit.u = hit.v = 0.0f;
    hit.prim_id = LRT_TRI_NO_HIT;
  }
  std::vector<lrt_hit> chunk_hits(nrays);
  size_t released_chunks = 0;
  for (EllipseSceneChunk &chunk : direct->ellipse_chunks) {
    if (!BuildDeferredGaussianChunk(opt, &chunk)) {
      lrt_vk_engine_destroy(vk);
      return false;
    }
    int traced = lrt_vk_trace_scene(vk, chunk.scene.get(), rays.data(),
                                    uint32_t(nrays), chunk_hits.data(), &err);
    if (traced < 0) {
      std::cerr << "Vulkan Gaussian chunk trace failed [" << chunk.first
                << ", " << (chunk.first + chunk.count) << "] (err=" << int(err)
                << "): " << lrt_vk_engine_last_error(vk) << "\n";
      lrt_vk_engine_destroy(vk);
      return false;
    }
    if(opt.stats) std::cerr<<"Vulkan Gaussian hit rays: "<<traced<<" / "<<nrays<<"\n";
    for (size_t i = 0; i < nrays; ++i) {
      if (chunk_hits[i].prim_id != LRT_TRI_NO_HIT &&
          chunk_hits[i].t < hits[i].t) {
        hits[i] = chunk_hits[i];
        hits[i].prim_id += static_cast<uint32_t>(chunk.first);
      }
    }
    // The nearest-hit reduction above is the only later consumer of the
    // LightRT scene.  Keep the compact TriInfo metadata for shading, but drop
    // the chunk BVH immediately so large Gaussian fields do not retain every
    // uploaded/build allocation until the final image write.
    chunk.scene.reset();
    ++released_chunks;
  }
  size_t total_ellipses = 0;
  for (const EllipseSceneChunk &chunk : direct->ellipse_chunks)
    total_ellipses += chunk.info.size();
  const bool ok = ShadeAndWriteGaussianImage(
      opt, direct->ellipse_chunks, rays, hits, w, h, spp);
  if (ok) {
    std::cerr << "native Gaussian ellipses: " << total_ellipses
              << " in " << direct->ellipse_chunks.size() << " Vulkan chunk(s)\n"
              << "released Gaussian BVH chunks: " << released_chunks << "\n"
              << "\nbackend: LightRT VK (native point/ellipse BVH)\n";
  }
  lrt_vk_engine_destroy(vk);
  return ok;
}

bool RunVulkanLightRTInstanced(
    const Options &opt, GpuInstancedScene &scene,
    const std::vector<lusdr::Texture> &textures, const CameraFrame &camera,
    int height) {
  if (scene.protos.empty() || scene.insts.empty()) return false;

  lrt_vk_engine_options vopts;
  std::memset(&vopts, 0, sizeof(vopts));
  vopts.device_index = opt.vulkan_device;
  vopts.prefer_discrete = 1;
  vopts.want_ray_tracing = 1;
  lrt_result vkerr = LRT_RESULT_OK;
  lrt_vk_engine *vk = lrt_vk_engine_create(&vopts, &vkerr);
  if (!vk) {
    std::cerr << "Failed to create LightRT Vulkan engine (err=" << int(vkerr) << ").\n";
    return false;
  }
  uint32_t vk_caps = lrt_vk_engine_caps(vk);
  if (!(vk_caps & LRT_VK_CAP_RAY_QUERY)) {
    std::cerr << "-vkInstanced needs ray query; falling back to the flat path.\n";
    lrt_vk_engine_destroy(vk);
    return false;
  }
  std::cerr << "Vulkan device: " << lrt_vk_engine_device_name(vk) << " ("
            << (lrt_vk_device_local_bytes(1) >> 20) << " MiB device-local)\n";

  // Marshal the prototype + instance lists for the C API (views into `scene`).
  std::vector<lrt_vk_proto> cprotos(scene.protos.size());
  uint64_t unique_tris = 0;
  for (size_t p = 0; p < scene.protos.size(); ++p) {
    const GpuInstProto &pr = scene.protos[p];
    cprotos[p].vertices = pr.verts.data();
    cprotos[p].nverts = uint32_t(pr.verts.size() / 3u);
    cprotos[p].indices = pr.idx.data();
    cprotos[p].ntris = pr.ntris;
    cprotos[p].cull_back_faces = !pr.double_sided && !opt.usdrecord_sidedness;
    unique_tris += pr.ntris;
  }
  std::vector<lrt_vk_instance> cinsts(scene.insts.size());
  uint64_t placed_tris = 0;
  for (size_t i = 0; i < scene.insts.size(); ++i) {
    std::memcpy(cinsts[i].transform, scene.insts[i].o2w, 12u * sizeof(float));
    cinsts[i].proto = scene.insts[i].proto;
    placed_tris += scene.protos[scene.insts[i].proto].ntris;
  }

  // Pick the hit encoding: the narrow (4-word) trace packs the hit as
  // instanceId*stride + localTri, which must fit 32 bits (ninsts*maxProtoTris <
  // 2^32). When it would overflow (Moana-island scale, a large prototype poisons
  // stride), use the wide (5-word) trace that stores instanceId + localTri
  // separately -- no product to overflow. The wide build is the MULTI-TLAS builder,
  // which additionally splits > ~16M instances across several TLASes (sharing one
  // BLAS set) so scenes past the device TLAS maxInstanceCount (2^24) -- the full
  // ~42.8M-instance Moana island -- render in full; it builds a single TLAS when
  // the scene fits, so smaller wide scenes are unaffected.
  uint32_t max_ntris = 1;
  for (const lrt_vk_proto &pr : cprotos)
    max_ntris = std::max(max_ntris, pr.ntris);
  bool wide = opt.vulkan_instanced_stream || uint64_t(cinsts.size()) * uint64_t(max_ntris) >= 0xFFFFFFFFull ||
              cinsts.size() > 16000000u;  // multi-TLAS also needs the wide decode
  // Debug: force the wide encoding on any scene to validate the wide path against
  // the narrow one (they must be pixel-identical).
  if (opt.force_wide) wide = true;

  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height;
  const int spp = std::max(1, opt.samples);
  size_t nrays = 0;
  if (!ValidateGpuFrameSize(w, h, spp, "Vulkan instanced", &nrays)) {
    lrt_vk_engine_destroy(vk);
    return false;
  }
  const uint32_t ray_count = uint32_t(nrays);
  std::vector<lrt_ray> rays;
  GenerateCameraRays(camera, w, h, spp, &rays);
  std::vector<InstSampleHit> decoded(nrays);

  lrt_result builderr = LRT_RESULT_OK, trerr = LRT_RESULT_OK;
  int traced = -1;
  uint32_t scene_ntlas = 1;
  double as_build_s = 0.0, trace_s = 0.0;
  auto t0 = std::chrono::steady_clock::now();
  size_t blas_batches = 1;
  const uint64_t batch_triangles = opt.inst_batch_tris;

  if (opt.vulkan_instanced_stream) {
    // Keep both BLAS residency and instance slices bounded. Prototype payloads
    // stay shared on the host; local instance IDs are mapped back after
    // tracing.
    blas_batches = 0;
    traced = 0;
    scene_ntlas = 0;
    std::vector<lrt_hit_wide> hits(nrays);
    std::vector<lrt_vk_instance> instances;
    std::vector<uint32_t> global_instances;
    for (size_t begin = 0; begin < cprotos.size();) {
      size_t end = begin;
      uint64_t triangles = 0;
      do {
        triangles += cprotos[end].ntris;
        ++end;
      } while (end < cprotos.size() &&
               uint64_t(cprotos[end].ntris) <=
                   batch_triangles - std::min(batch_triangles, triangles));
      instances.clear();
      global_instances.clear();
      for (size_t i = 0; i < cinsts.size(); ++i) {
        if (cinsts[i].proto < begin || cinsts[i].proto >= end) continue;
        instances.push_back(cinsts[i]);
        instances.back().proto -= uint32_t(begin);
        global_instances.push_back(uint32_t(i));
      }
      if (instances.empty()) {
        begin = end;
        continue;
      }
      t0 = std::chrono::steady_clock::now();
      lrt_vk_rtx_scene* rtx = lrt_vk_rtx_scene_build_instanced_streamed(
          vk, cprotos.data() + begin, uint32_t(end - begin), instances.data(),
          uint32_t(instances.size()), &builderr);
      as_build_s += SecsSince(t0);
      if (!rtx) {
        std::cerr << "Streamed BLAS batch build failed (rc=" << builderr
                  << ", prototypes " << begin << ".." << end << ").\n";
        lrt_vk_engine_destroy(vk);
        return false;
      }
      scene_ntlas += lrt_vk_rtx_scene_ntlas(rtx);
      ++blas_batches;
      t0 = std::chrono::steady_clock::now();
      const int count = lrt_vk_rtx_scene_trace_wide(
          vk, rtx, rays.data(), ray_count, hits.data(), &trerr);
      trace_s += SecsSince(t0);
      lrt_vk_rtx_scene_free(vk, rtx);
      if (count < 0) {
        traced = -1;
        break;
      }
      for (size_t i = 0; i < hits.size(); ++i) {
        const auto& hit = hits[i];
        if (hit.inst == UINT32_MAX) continue;
        if (hit.inst >= global_instances.size() || !std::isfinite(hit.t) ||
            hit.t < rays[i].tmin || hit.t > rays[i].tmax) {
          std::cerr << "Invalid hit returned by streamed BLAS batch.\n";
          lrt_vk_engine_destroy(vk);
          return false;
        }
        const uint32_t global = global_instances[hit.inst];
        if (hit.local >= scene.protos[scene.insts[global].proto].ntris) {
          std::cerr
              << "Out-of-range triangle returned by streamed BLAS batch.\n";
          lrt_vk_engine_destroy(vk);
          return false;
        }
        if (!decoded[i].valid || hit.t < decoded[i].t ||
            (hit.t == decoded[i].t && global < decoded[i].inst)) {
          decoded[i].valid = true;
          decoded[i].inst = global;
          decoded[i].local = hit.local;
          decoded[i].t = hit.t;
          decoded[i].u = hit.u;
          decoded[i].v = hit.v;
        }
      }
      if (opt.stats)
        std::cerr << "[gpu-stats] BLAS batch " << blas_batches << ": "
                  << triangles << " triangles, " << instances.size()
                  << " placements\n";
      begin = end;
    }
  } else if (wide) {
    lrt_vk_rtx_scene* rtx =
        opt.vulkan_instanced_stream
            ? lrt_vk_rtx_scene_build_instanced_streamed(
                  vk, cprotos.data(), uint32_t(cprotos.size()), cinsts.data(),
                  uint32_t(cinsts.size()), &builderr)
            : lrt_vk_rtx_scene_build_instanced_multi(
                  vk, cprotos.data(), uint32_t(cprotos.size()), cinsts.data(),
                  uint32_t(cinsts.size()), &builderr);
    as_build_s = SecsSince(t0);
    if (!rtx) {
      // OUT_OF_MEMORY here means the GPU ran out building the BLAS/TLAS set
      // (e.g. full Moana island: ~110k prototype BLAS exhaust VRAM). The flat
      // fallback would flatten to even MORE geometry and fail harder, so report
      // and stop rather than fall back. Lower -instBudget to render a
      // bounded subset.
      std::cerr << "-vkInstanced wide/multi build failed (rc=" << builderr
                << ")"
                << "; no image produced. Inspect Vulkan diagnostics for "
                   "allocation or device faults.\n";
      lrt_vk_engine_destroy(vk);
      return false;
    }
    scene_ntlas = lrt_vk_rtx_scene_ntlas(rtx);
    scene.stride = max_ntris;  // reported only; wide decode does not use it
    std::vector<lrt_hit_wide> hits(rays.size());
    t0 = std::chrono::steady_clock::now();
    traced = lrt_vk_rtx_scene_trace_wide(vk, rtx, rays.data(), ray_count,
                                         hits.data(), &trerr);
    trace_s = SecsSince(t0);
    lrt_vk_rtx_scene_free(vk, rtx);
    if (traced >= 0)
      for (size_t i = 0; i < hits.size(); ++i) {
        const lrt_hit_wide& hd = hits[i];
        decoded[i].valid = hd.inst != 0xFFFFFFFFu;
        decoded[i].inst = hd.inst;
        decoded[i].local = hd.local;
        decoded[i].t = hd.t;
        decoded[i].u = hd.u;
        decoded[i].v = hd.v;
      }
  } else {
    uint32_t stride = 0;
    lrt_vk_rtx_scene *rtx = lrt_vk_rtx_scene_build_instanced(
        vk, cprotos.data(), uint32_t(cprotos.size()), cinsts.data(),
        uint32_t(cinsts.size()), &stride, &builderr);
    as_build_s = SecsSince(t0);
    if (!rtx) {
      std::cerr << "-vkInstanced build failed (rc=" << builderr
                << "); falling back to the flat path.\n";
      lrt_vk_engine_destroy(vk);
      return false;
    }
    scene.stride = stride;
    std::vector<lrt_hit> hits(rays.size());
    t0 = std::chrono::steady_clock::now();
    traced = lrt_vk_rtx_scene_trace(vk, rtx, rays.data(), ray_count,
                                    hits.data(), &trerr);
    trace_s = SecsSince(t0);
    lrt_vk_rtx_scene_free(vk, rtx);
    if (traced >= 0)
      for (size_t i = 0; i < hits.size(); ++i) {
        const lrt_hit &hd = hits[i];
        decoded[i].valid = hd.prim_id != 0xFFFFFFFFu && stride != 0;
        if (decoded[i].valid) {
          decoded[i].inst = hd.prim_id / stride;
          decoded[i].local = hd.prim_id % stride;
        }
        decoded[i].t = hd.t;
        decoded[i].u = hd.u;
        decoded[i].v = hd.v;
      }
  }
  if (traced < 0) {
    std::cerr << "Vulkan instanced trace failed (rc=" << trerr << ").\n";
    lrt_vk_engine_destroy(vk);
    return false;
  }

  t0 = std::chrono::steady_clock::now();
  bool ok = ShadeAndWriteImageInstanced(opt, scene, textures, rays, decoded, w,
                                        h, spp);
  if (opt.stats) {
    std::cerr << "[gpu-stats] as-build " << as_build_s << " s, trace+decode "
              << trace_s << " s, shade+write " << SecsSince(t0) << " s\n";
  }
  if (ok) {
    std::cerr << "backend: LightRT VK (ray_query, two-level TLAS, "
              << (wide ? "wide 64-bit hit id" : "32-bit hit id");
    if (scene_ntlas > 1) std::cerr << ", " << scene_ntlas << "-way multi-TLAS";
    if (opt.vulkan_instanced_stream) std::cerr << ", streamed residency, " << blas_batches << " BLAS batches";
    std::cerr << ")\n";
    std::cerr << "instanced: " << scene.protos.size() << " prototypes ("
              << unique_tris << " unique tris) x " << scene.insts.size()
              << " instances = " << placed_tris << " placed tris; BLAS memory "
              << "stores " << unique_tris << " (vs " << placed_tris
              << " flattened)\n";
  }
  lrt_vk_engine_destroy(vk);
  return ok;
}

}  // namespace lusdr
#endif  // HAVE_VULKAN
