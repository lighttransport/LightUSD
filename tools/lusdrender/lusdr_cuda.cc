// SPDX-License-Identifier: Apache-2.0
// Adapter from lusdrender's streamed flat geometry to the GPU RT core shared
// with lusdview. Material enrichment is performed before this boundary; this
// file also bridges semantic texture slots to the descriptor graph ABI.
#if defined(HAVE_CUDA_RT) || defined(HAVE_HIP)

#include "ptex_atlas.hh"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#ifdef HAVE_CUDA_RT
#include "cuda/cuda_raytracer.hh"
#endif
#ifdef HAVE_HIP
#include "hip/hip_raytracer.hh"
#endif
#include "rt_scene_build.hh"
#include "texture_tools.hh"
#include "lightrt_mtlx_bridge.hh"
#include "light3d/math.h"
#include "lusdr_volume.hh"
#include <type_traits>
#include "lusdr_camera.hh"
#include "lusdr_gsplat_cycles.hh"
#include "image-writer.hh"
#include "lusdr_context.hh"
#include "lusdr_gpu_common.hh"

namespace lusdr {
namespace {

// Descriptor ray tracing consumes graph routes rather than the legacy texture
// slots. Preserve connected PreviewSurface inputs when no retained graph route
// supplies that lane (MaterialX graphs remain authoritative).
void SetIdentity(float m[16]) {
  std::fill(m, m + 16, 0.0f);
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}

std::vector<uint8_t> ToneMapLinear(const std::vector<float> &linear,
                                   int width, int height, float exposure) {
  std::vector<uint8_t> rgba(
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 255u);
  const float gain = std::exp2(exposure);
  const auto aces = [](float x) {
    return std::max(0.0f, std::min(1.0f,
        (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f)));
  };
  const auto srgb = [](float x) {
    return x <= 0.0031308f ? 12.92f * x
                           : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
  };
  if (linear.size() != rgba.size()) return rgba;
  for (size_t i = 0; i < rgba.size(); i += 4u) {
    for (size_t channel = 0; channel < 3u; ++channel) {
      const float mapped = srgb(aces(std::max(0.0f, linear[i + channel]) * gain));
      rgba[i + channel] = static_cast<uint8_t>(std::lround(
          std::max(0.0f, std::min(1.0f, mapped)) * 255.0f));
    }
  }
  return rgba;
}

bool MakeDrawScene(const std::vector<Vec3> &base_colors,
                   const std::vector<RTPreviewStats::MeshGeometry> &geos,
                   const std::vector<ResolvedMat> &materials,
                   const std::vector<Texture> &textures,
                   const LightCache &lights,
                   const std::string &asset_path,
                   lusdview::DrawScene *scene,
                   GpuTextureTarget texture_target) {
  if (!scene) return false;
  const bool raster = texture_target == GpuTextureTarget::Raster;
  const bool flip_texture_rows = texture_target != GpuTextureTarget::NativeVulkan;
  *scene = lusdview::DrawScene{};
  const auto append_light = [&](const PreviewLight &src) {
    lusdview::DrawLightCPU dst;
    dst.name = "lusdrender_light_" + std::to_string(scene->lights.size());
    switch (src.kind) {
      case PreviewLight::Kind::Point: dst.type = lusdview::DrawLightCPU::Type::Point; break;
      case PreviewLight::Kind::Sphere: dst.type = lusdview::DrawLightCPU::Type::Sphere; break;
      case PreviewLight::Kind::Rect: dst.type = lusdview::DrawLightCPU::Type::Rect; break;
      case PreviewLight::Kind::Disk: dst.type = lusdview::DrawLightCPU::Type::Disk; break;
      case PreviewLight::Kind::Cylinder: dst.type = lusdview::DrawLightCPU::Type::Cylinder; break;
      case PreviewLight::Kind::Distant: dst.type = lusdview::DrawLightCPU::Type::Distant; break;
      case PreviewLight::Kind::Dome: dst.type = lusdview::DrawLightCPU::Type::Dome; break;
      case PreviewLight::Kind::Mesh: dst.type = lusdview::DrawLightCPU::Type::Geometry; break;
    }
    const float position[3] = {src.position.x, src.position.y, src.position.z};
    const float direction[3] = {src.direction.x, src.direction.y, src.direction.z};
    const float color[3] = {src.radiance.x, src.radiance.y, src.radiance.z};
    for (size_t c = 0; c < 3u; ++c) {
      dst.position[c] = position[c];
      dst.direction[c] = direction[c];
      dst.color[c] = color[c];
      dst.effectiveColor[c] = color[c];
      dst.normalizedColor[c] = color[c];
    }
    dst.radius = src.radius;
    dst.width = src.width;
    dst.height = src.height;
    dst.length = src.length;
    dst.area = src.area;
    dst.invArea = src.area > 0.0f ? 1.0f / src.area : 0.0f;
    if (src.kind == PreviewLight::Kind::Rect ||
        src.kind == PreviewLight::Kind::Disk ||
        src.kind == PreviewLight::Kind::Cylinder) {
      const Vec3 basis[] = {src.axis_u, src.axis_v, Mul(src.direction, -1.0f)};
      for (int axis = 0; axis < 3; ++axis) {
        dst.transform[axis * 4] = basis[axis].x;
        dst.transform[axis * 4 + 1] = basis[axis].y;
        dst.transform[axis * 4 + 2] = basis[axis].z;
      }
    }
    if (src.kind == PreviewLight::Kind::Mesh) {
      dst.geometryTriOffset = src.tri_id;
      dst.geometryTriCount = src.tri_id >= 0 ? 1 : 0;
    }
    if (src.kind == PreviewLight::Kind::Dome) {
      dst.domeCameraVisible = !src.camera_hidden;
      const EnvImage &dome = lights.dome_image;
      if (!dome.pixels.empty()) {
        const int width = std::min(dome.width, 1024);
        const int height = std::min(dome.height, 512);
        std::vector<float> rgb(static_cast<size_t>(width) * height * 3u);
        for (int y = 0; y < height; ++y) {
          const int sy = static_cast<int>(static_cast<int64_t>(y) * dome.height / height);
          for (int x = 0; x < width; ++x) {
            const int sx = static_cast<int>(static_cast<int64_t>(x) * dome.width / width);
            const Vec3 &pixel = dome.pixels[static_cast<size_t>(sy) * dome.width + sx];
            const size_t dst_index = (static_cast<size_t>(y) * width + x) * 3u;
            rgb[dst_index] = pixel.x;
            rgb[dst_index + 1] = pixel.y;
            rgb[dst_index + 2] = pixel.z;
          }
        }
        if (lusdview::TexToolsBuildDomeIbl(rgb.data(), width, height, false, &dst.ibl)) {
          dst.domeTextureFormat =
              lusdview::DrawLightCPU::DomeTextureFormat::Latlong;
          // LIGHTUSD_DOME_IBL_DEBUG prints the baked cube means so a dim or
          // over-bright dome can be traced to the bake rather than the
          // split-sum shader.
          if (std::getenv("LIGHTUSD_DOME_IBL_DEBUG")) {
            const auto mean_of = [](const std::vector<float> &v) {
              double sum = 0.0;
              for (float x : v) sum += x;
              return v.empty() ? 0.0 : sum / double(v.size());
            };
            std::fprintf(stderr,
                         "dome ibl: radiance=%.4f,%.4f,%.4f irr_mean=%.4f "
                         "spec0_mean=%.4f specN_mean=%.4f lut_mean=%.4f "
                         "faces=%d/%d\n",
                         double(color[0]), double(color[1]), double(color[2]),
                         mean_of(dst.ibl.irradiance),
                         dst.ibl.specLevels.empty() ? 0.0
                                                : mean_of(dst.ibl.specLevels.front()),
                         dst.ibl.specLevels.empty() ? 0.0
                                                : mean_of(dst.ibl.specLevels.back()),
                         mean_of(dst.ibl.brdfLut), dst.ibl.irrFaceSize,
                         dst.ibl.specFaceSize);
          }
        }
      }
      // The Vulkan descriptor path reads length as "hidden from camera" and
      // position/direction as the dome's local X/Y axes (zero = identity).
      dst.length = src.camera_hidden ? 1.0f : 0.0f;
      // Raster IBL reads the world-space basis from the matrix, while the
      // compact ray-tracing light descriptor also uses position/direction.
      const Vec3 basis[] = {lights.dome_rx, lights.dome_ry, lights.dome_rz};
      for (int col = 0; col < 3; ++col) {
        dst.transform[4 * col] = basis[col].x;
        dst.transform[4 * col + 1] = basis[col].y;
        dst.transform[4 * col + 2] = basis[col].z;
      }
      dst.transform[15] = 1.0f;
      if (lights.dome_rotated) {
        dst.position[0] = lights.dome_rx.x; dst.position[1] = lights.dome_rx.y;
        dst.position[2] = lights.dome_rx.z;
        dst.direction[0] = lights.dome_ry.x; dst.direction[1] = lights.dome_ry.y;
        dst.direction[2] = lights.dome_ry.z;
      }
    }
    dst.shadowEnable = src.shadow_enable;
    // angle is unused for point lights; -1 marks constant (no 1/d^2) falloff
    // for the reference camera light.
    dst.angle = src.constant_attenuation ? -1.0f : src.distant_angle;
    scene->lights.push_back(std::move(dst));
  };
  for (const PreviewLight &light : lights.finite) append_light(light);
  for (const PreviewLight &light : lights.mesh) append_light(light);
  if (lights.has_dome) append_light(lights.dome);
  float lo[3] = {std::numeric_limits<float>::max(),
                 std::numeric_limits<float>::max(),
                 std::numeric_limits<float>::max()};
  float hi[3] = {-std::numeric_limits<float>::max(),
                 -std::numeric_limits<float>::max(),
                 -std::numeric_limits<float>::max()};
  scene->textures.reserve(textures.size());
  for (const Texture &src : textures) {
    lusdview::DrawTextureCPU dst;
    dst.assetIdentifier = src.asset_path;
    dst.srgb = src.srgb;
    // Raster texture samplers can decode sRGB, but cannot apply an arbitrary
    // USD color-space transfer function and primaries matrix. Convert those
    // textures to sRGB/Rec.709 on upload so hardware filtering operates in
    // the renderer's linear shading space. Ray paths retain their own color
    // management and use this function without row flipping.
    const bool convert_color = raster && !src.is_ptex &&
                               !src.color_transform.bypass;
    if (convert_color) dst.srgb = true;
    dst.wrapS = src.wrap_s == WrapMode::Clamp ? 0
                : src.wrap_s == WrapMode::Mirror ? 2
                : src.wrap_s == WrapMode::Black ? 3 : 1;
    dst.wrapT = src.wrap_t == WrapMode::Clamp ? 0
                : src.wrap_t == WrapMode::Mirror ? 2
                : src.wrap_t == WrapMode::Black ? 3 : 1;
    auto convert_image = [flip_texture_rows, convert_color, &src](int width, int height, int channels,
                            const std::vector<uint8_t> &pixels,
                            light3d::Image *image) {
      image->width = width;
      image->height = height;
      image->channels = 4;
      image->data.resize(size_t(width) * size_t(height) * 4u, 255u);
      for (size_t p = 0; p < size_t(width) * size_t(height); ++p) {
        // USD shader UVs start at the lower left; decoded images start at the
        // upper left. Native Vulkan flips V at lookup. The shared ray tracer
        // and raster paths sample bottom-up GPU textures directly.
        const size_t source_pixel = flip_texture_rows ?
            (size_t(height - 1) - p / size_t(width)) * size_t(width) +
            p % size_t(width) : p;
        for (int c = 0; c < 3; ++c) {
          const int source = channels < 3 ? 0 : c;
          image->data[p * 4u + size_t(c)] = pixels[source_pixel * size_t(channels) + size_t(source)];
        }
        if (convert_color) {
          float rgb[3] = {float(image->data[p * 4u]) / 255.0f,
                          float(image->data[p * 4u + 1u]) / 255.0f,
                          float(image->data[p * 4u + 2u]) / 255.0f};
          lightusd::color::TransformRGB(src.color_transform, rgb);
          for (int c = 0; c < 3; ++c) {
            const float x = std::max(0.0f, std::min(1.0f, rgb[c]));
            const float encoded = x <= 0.0031308f ? 12.92f * x
                : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
            image->data[p * 4u + size_t(c)] = uint8_t(std::lround(encoded * 255.0f));
          }
        }
        if (channels == 2 || channels == 4)
          image->data[p * 4u + 3u] = pixels[source_pixel * size_t(channels) + size_t(channels - 1)];
      }
    };
    auto converted_mips = [](const light3d::Image &image,
                             std::vector<light3d::Image> *out) {
      Texture linear_mips;
      linear_mips.width = image.width;
      linear_mips.height = image.height;
      linear_mips.channels = 4;
      linear_mips.srgb = true;
      linear_mips.pixels = image.data;
      linear_mips.build_mips();
      out->reserve(linear_mips.mips.size());
      for (Texture::Mip &mip : linear_mips.mips) {
        light3d::Image result;
        result.width = mip.w;
        result.height = mip.h;
        result.channels = 4;
        result.data = std::move(mip.data);
        out->push_back(std::move(result));
      }
    };
    if (src.is_ptex) {
      // Lazy Ptex source: build the face atlas only now, for textures a
      // DrawScene consumer (the Vulkan descriptor path) actually binds.
      if (src.ptex && src.ptex->reader()) {
        const lightusd::ptx::Reader &reader = *src.ptex->reader();
        lusdview::PtexAtlasOptions atlas_options;
        uint32_t max_edge = 0;
        for (const lightusd::ptx::FaceInfo &fi : reader.info().faceInfo)
          max_edge = std::max(max_edge, std::max(fi.width(), fi.height()));
        atlas_options.maxFaceEdge = std::max(1u, std::min(max_edge, src.ptex_max_face_edge));
        atlas_options.maxAtlasBytes = 256ull * 1024ull * 1024ull;
        // Keep a short per-face minification chain in the same atlas so the
        // descriptor shader can pick a level from the ray footprint.
        atlas_options.mipLevels =
            std::max(1u, std::min(8u, src.ptex_mip_levels));
        lusdview::PtexAtlasBuildStats atlas_stats;
        std::string atlas_err;
        if (lusdview::BuildPtexAtlas(reader, atlas_options, src.srgb,
                                     &dst.image, &dst.ptexFaceRects,
                                     &atlas_stats, &atlas_err)) {
          dst.isPtex = true;
          dst.ptexFaces = src.ptex_faces;
          dst.ptexMipLevels = atlas_stats.mipLevels;
          dst.ptexRectTexelOffset = atlas_stats.rectTexelOffset;
          dst.ptexAtlasBytes = dst.image.data.size();
          dst.ptexDownsampledFaces = atlas_stats.downsampledFaces;
        } else {
          std::cerr << "WARN: Ptex atlas for " << src.ptex_path << ": "
                    << atlas_err << "\n";
        }
      }
    } else if (!src.is_udim) {
      convert_image(src.width, src.height, src.channels, src.pixels, &dst.image);
      if (convert_color) {
        converted_mips(dst.image, &dst.mipImages);
      } else if (raster) {
        dst.mipImages.reserve(src.mips.size());
        for (const Texture::Mip &mip : src.mips) {
          light3d::Image image;
          convert_image(mip.w, mip.h, src.channels, mip.data, &image);
          dst.mipImages.push_back(std::move(image));
        }
      }
    } else {
      dst.isUdim = true;
      // USD's v with rows flipped bottom-up (or native Vulkan: flipped v,
      // top-first rows, as lusdview): the UDIM tile row follows.
      dst.udimUsdRows = flip_texture_rows;
      for (const Texture::UdimTile &tile : src.udim_tiles) {
        lusdview::DrawUdimTileCPU out_tile;
        out_tile.udim = static_cast<uint32_t>(tile.udim);
        out_tile.u = static_cast<uint32_t>((tile.udim - 1001) % 10);
        out_tile.v = static_cast<uint32_t>((tile.udim - 1001) / 10);
        convert_image(tile.width, tile.height, tile.channels, tile.pixels,
                      &out_tile.image);
        if (convert_color) {
          converted_mips(out_tile.image, &out_tile.mipImages);
        } else if (raster) {
          out_tile.mipImages.reserve(tile.mips.size());
          for (const Texture::Mip &mip : tile.mips) {
            light3d::Image image;
            convert_image(mip.w, mip.h, tile.channels, mip.data, &image);
            out_tile.mipImages.push_back(std::move(image));
          }
        }
        dst.udimTiles.push_back(std::move(out_tile));
      }
    }
    scene->textures.push_back(std::move(dst));
  }

  const auto convert_material = [&](size_t mi, const Vec3 &color,
                                    const ResolvedMat *resolved) {
    lusdview::DrawMaterialCPU mat;
    mat.name = "lusdrender_material_" + std::to_string(mi);
    // MaterialX image paths are relative to the containing USD layer. The
    // streamed resolver has already populated the semantic texture slots, but
    // arbitrary ND_image nodes in the retained graph still need this base path.
    mat.absPath = asset_path;
    mat.baseColor[0] = color.x;
    mat.baseColor[1] = color.y;
    mat.baseColor[2] = color.z;
    if (resolved) {
      const ResolvedMat &material_src = *resolved;
      mat.baseColor[0] = material_src.base_color.x;
      mat.baseColor[1] = material_src.base_color.y;
      mat.baseColor[2] = material_src.base_color.z;
      mat.baseColorTex = material_src.tex_id;
      mat.roughness = material_src.roughness;
      mat.metallic = material_src.metallic;
      mat.normalTex = material_src.normal_tex_id;
      mat.coatNormalTex = material_src.coat_normal_tex_id;
      mat.roughnessTex = material_src.rough_tex.id;
      mat.metallicTex = material_src.metal_tex.id;
      mat.emissive[0] = material_src.emission.x;
      mat.emissive[1] = material_src.emission.y;
      mat.emissive[2] = material_src.emission.z;
      mat.emissiveTex = material_src.emission_tex_id;
      mat.occlusion = material_src.occlusion;
      mat.occlusionTex = material_src.occ_tex.id;
      mat.opacityTex = material_src.opacity_tex.id;
      mat.alpha = material_src.opacity;
      mat.alphaCutoff = material_src.opacity_threshold;
      mat.alphaMode = material_src.opacity_threshold > 0.0f
                          ? static_cast<int>(lusdview::AlphaMode::Mask)
                          : (material_src.opacity < 1.0f ||
                             material_src.opacity_tex.id >= 0)
                                ? static_cast<int>(lusdview::AlphaMode::Blend)
                                : static_cast<int>(lusdview::AlphaMode::Opaque);
      mat.coatWeight = material_src.clearcoat;
      mat.coatRoughness = material_src.clearcoat_roughness;
      mat.coatWeightTex = material_src.clearcoat_tex.id;
      mat.coatRoughnessTex = material_src.clearcoat_rough_tex.id;
      mat.displacementConst = material_src.displacement;
      mat.displacementTex = material_src.displacement_tex.id;
      mat.displacementTexScale = material_src.displacement_tex.scale;
      mat.displacementTexBias = material_src.displacement_tex.bias;
      mat.specularColor[0] = material_src.specular_color.x;
      mat.specularColor[1] = material_src.specular_color.y;
      mat.specularColor[2] = material_src.specular_color.z;
      mat.specularColorTex = material_src.specular_tex_id;
      mat.ior = material_src.ior;
      mat.useSpecularWorkflow = material_src.use_specular_workflow != 0;
      // A PreviewSurface also gets an OpenPBR constant block, but it is not an
      // authored OpenPBR surface: the glass-by-opacity rule still applies to it.
      mat.hasOpenPBRSurface =
          material_src.has_openpbr && !material_src.is_preview_surface;
      mat.hasUsdPreviewSurface = material_src.is_preview_surface;
      mat.hasLightRtOpenPBR = material_src.has_openpbr;
      mat.lightRtOpenPBR = material_src.openpbr;
      mat.materialXNodeGraphJson = material_src.materialx_graph_json;
      const auto set_sample = [&](uint32_t lane, int texture, int channel,
                                  const ScalarTex *scalar,
                                  lusdview::DrawTexSampleCPU *sample,
                                  bool color_slot = false) {
        sample->tex = texture;
        sample->channel = channel;
        // Which geometry UV stream this lane samples, recorded per material by
        // ResolveMeshMaterialTydraCore. RouteSemanticTextures turns it into the
        // Texcoord node's second-set flag consumed by the vkr shader.
        sample->uvSet =
            static_cast<int>(RtTexUvSet(material_src.uv_set_bits, lane));
        const UvXform &uv = material_src.uv_xforms[lane];
        sample->uv.m00 = uv.m00;
        sample->uv.m01 = uv.m01;
        sample->uv.m10 = uv.m10;
        sample->uv.m11 = uv.m11;
        sample->uv.tx = uv.tx;
        sample->uv.ty = uv.ty;
        if (texture >= 0 && size_t(texture) < scene->textures.size()) {
          const auto &image = scene->textures[size_t(texture)];
          sample->wrapS = static_cast<lusdview::WrapMode>(image.wrapS);
          sample->wrapT = static_cast<lusdview::WrapMode>(image.wrapT);
        }
        const bool vector_slot = lane == kRtTexUvNormal ||
                                 lane == kRtTexUvCoatNormal;
        if ((color_slot || vector_slot) && texture >= 0 &&
            size_t(texture) < textures.size()) {
          const Texture& source=textures[size_t(texture)];
          sample->scale[0]=source.scale.x;sample->scale[1]=source.scale.y;sample->scale[2]=source.scale.z;
          sample->bias[0]=source.bias.x;sample->bias[1]=source.bias.y;sample->bias[2]=source.bias.z;
        }
        if (scalar) {
          sample->scale[0] = scalar->scale;
          sample->bias[0] = scalar->bias;
        }
      };
      set_sample(kRtTexUvBase, material_src.tex_id, -1, nullptr,
                 &mat.baseColorSample, true);
      set_sample(kRtTexUvSpecular, material_src.specular_tex_id, -1, nullptr,
                 &mat.specularColorSample, true);
      set_sample(kRtTexUvNormal, material_src.normal_tex_id, -1, nullptr,
                 &mat.normalSample);
      set_sample(kRtTexUvCoatNormal, material_src.coat_normal_tex_id, -1,
                 nullptr, &mat.coatNormalSample);
      set_sample(kRtTexUvDisplacement, material_src.displacement_tex.id,
                 material_src.displacement_tex.ch,
                 &material_src.displacement_tex, &mat.displacementSample);
      set_sample(kRtTexUvRoughness, material_src.rough_tex.id,
                 material_src.rough_tex.ch, &material_src.rough_tex,
                 &mat.roughnessSample);
      set_sample(kRtTexUvMetallic, material_src.metal_tex.id,
                 material_src.metal_tex.ch, &material_src.metal_tex,
                 &mat.metallicSample);
      set_sample(kRtTexUvEmissive, material_src.emission_tex_id, -1, nullptr,
                 &mat.emissiveSample, true);
      set_sample(kRtTexUvOcclusion, material_src.occ_tex.id,
                 material_src.occ_tex.ch, &material_src.occ_tex,
                 &mat.occlusionSample);
      set_sample(kRtTexUvOpacity, material_src.opacity_tex.id,
                 material_src.opacity_tex.ch, &material_src.opacity_tex,
                 &mat.opacitySample);
      set_sample(kRtTexUvCoatWeight, material_src.clearcoat_tex.id,
                 material_src.clearcoat_tex.ch, &material_src.clearcoat_tex,
                 &mat.coatWeightSample);
      set_sample(kRtTexUvCoatRoughness, material_src.clearcoat_rough_tex.id,
                 material_src.clearcoat_rough_tex.ch,
                 &material_src.clearcoat_rough_tex,
                 &mat.coatRoughnessSample);
      mat.roughnessChannel = material_src.rough_tex.ch;
      mat.metallicChannel = material_src.metal_tex.ch;
      mat.occlusionChannel = material_src.occ_tex.ch;
      mat.opacityChannel = material_src.opacity_tex.ch;
      mat.roughnessTexScale = material_src.rough_tex.scale;
      mat.roughnessTexBias = material_src.rough_tex.bias;
      mat.metallicTexScale = material_src.metal_tex.scale;
      mat.metallicTexBias = material_src.metal_tex.bias;
      mat.occlusionTexScale = material_src.occ_tex.scale;
      mat.occlusionTexBias = material_src.occ_tex.bias;
      mat.opacityTexScale = material_src.opacity_tex.scale;
      mat.opacityTexBias = material_src.opacity_tex.bias;
      if (!mat.materialXNodeGraphJson.empty()) {
        std::string graph_error;
        if (!lusdview::CompileMaterialXGraphRuntime(&mat, &graph_error)) {
          std::cerr << "MaterialX graph fallback for material " << mi << ": "
                    << graph_error << "\n";
        }
      }
      // The PreviewSurface compatibility conversion can reuse an OpenPBR
      // coat-color image as its diffuse texture. The CPU preview needs that
      // fallback, but the executable MaterialX coat route already evaluates
      // the authored image. Detect that shared image in the coat route before
      // RouteSemanticTextures turns the fallback into an extra base-color
      // graph output.
      bool coat_route_uses_base_texture = false;
      const auto& graph = mat.materialXGraph;
      if (graph.valid && graph.output[0] < 0 && graph.output[14] >= 0 &&
          mat.baseColorTex >= 0) {
        const auto normalize_asset = [&](std::filesystem::path path) {
          if (path.is_relative() && !mat.absPath.empty())
            path = std::filesystem::path(mat.absPath).parent_path() / path;
          std::error_code error;
          const auto absolute = std::filesystem::absolute(path, error);
          return (error ? path : absolute).lexically_normal();
        };
        std::filesystem::path base_asset;
        if (size_t(mat.baseColorTex) < scene->textures.size()) {
          base_asset = normalize_asset(
              scene->textures[size_t(mat.baseColorTex)].assetIdentifier);
        }
        std::vector<int> pending{graph.output[14]};
        std::vector<uint8_t> visited(graph.nodes.size(), 0);
        while (!pending.empty()) {
          const int node_id = pending.back();
          pending.pop_back();
          if (node_id < 0 || size_t(node_id) >= graph.nodes.size() ||
              visited[size_t(node_id)]) continue;
          visited[size_t(node_id)] = 1;
          const auto& node = graph.nodes[size_t(node_id)];
          bool same_texture = node.textureId == mat.baseColorTex;
          if (!same_texture && !node.imagePath.empty() &&
              !base_asset.empty() && !mat.absPath.empty()) {
            const auto graph_asset = normalize_asset(node.imagePath);
            same_texture = graph_asset == base_asset;
          }
          if (same_texture) {
            coat_route_uses_base_texture = true;
            break;
          }
          for (int input : node.input) if (input >= 0) pending.push_back(input);
          if (node.auxInput >= 0) pending.push_back(node.auxInput);
        }
      }
      if (mat.materialXGraph.valid && mat.materialXGraph.output[14] >= 0 &&
          mat.materialXGraph.output[0] >= 0 && coat_route_uses_base_texture &&
          !material_src.tex_id_is_coat_color_fallback) {
        mat.baseColorTex = -1;
        mat.baseColorSample.tex = -1;
      }
    }
    lusdview::RouteSemanticTextures(&mat);
    if (resolved && resolved->tex_id_is_coat_color_fallback) {
      // Keep the CPU preview's coat-image-as-base fallback in raster shading.
      // RouteSemanticTextures can install an equivalent graph route at output
      // 0; overriding it here lets the ordinary base-color sampler consume the
      // fallback without discarding the authored coat-color graph route.
      mat.materialXGraph.output[0] = -1;
    }
    if (!mat.hasLightRtOpenPBR) lusdview::BakeRealtimePbrMaterial(&mat);
    return mat;
  };
  scene->materials.reserve(geos.size());
  scene->meshes.reserve(geos.size());
  for (size_t mi = 0; mi < geos.size(); ++mi) {
    const auto &src = geos[mi];
    if (src.positions.size() % 3u != 0u || src.indices.size() % 3u != 0u)
      return false;
    const size_t nv = src.positions.size() / 3u;
    const Vec3 color = mi < base_colors.size()
                           ? base_colors[mi]
                           : Vec3{0.5f, 0.5f, 0.5f};
    scene->materials.push_back(convert_material(
        mi, color, mi < materials.size() ? &materials[mi] : nullptr));

    lusdview::DrawMeshCPU mesh;
    mesh.name = "lusdrender_mesh_" + std::to_string(mi);
    SetIdentity(mesh.world);
    mesh.doubleSided = src.double_sided;
    mesh.vertices.resize(nv);
    if (src.uvs1.size() == nv * 2u) mesh.uv1 = src.uvs1;
    for (size_t vi = 0; vi < nv; ++vi) {
      lusdview::DrawVertex &v = mesh.vertices[vi];
      v.px = src.positions[vi * 3u + 0u];
      v.py = src.positions[vi * 3u + 1u];
      v.pz = src.positions[vi * 3u + 2u];
      if (src.normals.size() == src.positions.size()) {
        v.nx = src.normals[vi * 3u + 0u];
        v.ny = src.normals[vi * 3u + 1u];
        v.nz = src.normals[vi * 3u + 2u];
      } else {
        v.nx = 0.0f;
        v.ny = 1.0f;
        v.nz = 0.0f;
        mesh.geometricNormal = true;
      }
      if (src.uvs.size() == nv * 2u) {
        v.u = src.uvs[vi * 2u + 0u];
        v.v = src.uvs[vi * 2u + 1u];
      } else {
        v.u = v.v = 0.0f;
      }
      lo[0] = std::min(lo[0], v.px);
      lo[1] = std::min(lo[1], v.py);
      lo[2] = std::min(lo[2], v.pz);
      hi[0] = std::max(hi[0], v.px);
      hi[1] = std::max(hi[1], v.py);
      hi[2] = std::max(hi[2], v.pz);
    }
    mesh.indices = src.indices;
    lusdview::DrawSubmesh sub;
    sub.indexCount = static_cast<uint32_t>(mesh.indices.size());
    sub.materialId = static_cast<int>(mi);
    mesh.submeshes.push_back(sub);
    const size_t first_tri = scene->triangleCount;
    if (mi < materials.size() && materials[mi].area_light) {
      constexpr size_t kMaxGeometryLights = 1024;
      for (size_t ti = 0; ti + 2u < src.indices.size() &&
                          scene->lights.size() < kMaxGeometryLights;
           ti += 3u) {
        const uint32_t ia = src.indices[ti], ib = src.indices[ti + 1u],
                       ic = src.indices[ti + 2u];
        if (size_t(std::max({ia, ib, ic})) >= mesh.vertices.size()) continue;
        const lusdview::DrawVertex &a = mesh.vertices[ia], &b = mesh.vertices[ib],
                                   &c = mesh.vertices[ic];
        const Vec3 pa{a.px, a.py, a.pz}, pb{b.px, b.py, b.pz},
                   pc{c.px, c.py, c.pz};
        const Vec3 cross_e = Cross(Sub(pb, pa), Sub(pc, pa));
        const float area = 0.5f * Length(cross_e);
        if (!(area > 1.0e-10f)) continue;
        const Vec3 n = Normalize(cross_e);
        lusdview::DrawLightCPU light;
        light.name = "lusdrender_mesh_triangle_" + std::to_string(first_tri + ti / 3u);
        light.type = lusdview::DrawLightCPU::Type::Geometry;
        light.position[0] = (pa.x + pb.x + pc.x) / 3.0f;
        light.position[1] = (pa.y + pb.y + pc.y) / 3.0f;
        light.position[2] = (pa.z + pb.z + pc.z) / 3.0f;
        light.direction[0] = -n.x; light.direction[1] = -n.y;
        light.direction[2] = -n.z;
        light.area = area; light.invArea = 1.0f / area;
        light.geometryTriOffset = static_cast<int>(first_tri + ti / 3u);
        light.geometryTriCount = 1;
        const Vec3 e = materials[mi].emission;
        for (int lane = 0; lane < 3; ++lane) {
          const float value = lane == 0 ? e.x : (lane == 1 ? e.y : e.z);
          light.color[lane] = value;
          light.effectiveColor[lane] = value;
          light.normalizedColor[lane] = value;
        }
        scene->lights.push_back(std::move(light));
      }
    }
    scene->triangleCount += mesh.indices.size() / 3u;
    scene->vertexCount += mesh.vertices.size();
    scene->meshes.push_back(std::move(mesh));
  }
  if (scene->meshes.empty()) return false;
  // Back materials follow the fronts, so that material i stays that of mesh i.
  for (size_t mi = 0; mi < std::min(scene->meshes.size(), materials.size()); ++mi) {
    const ResolvedMat *back = materials[mi].back_material.get();
    if (!back) continue;
    scene->meshes[mi].submeshes[0].backfaceMaterialId =
        static_cast<int>(scene->materials.size());
    scene->materials.push_back(
        convert_material(scene->materials.size(), back->base_color, back));
  }
  if (scene->lights.empty()) {
    PreviewLight preview;
    preview.kind = PreviewLight::Kind::Distant;
    preview.direction = Vec3{-0.5f, -0.8f, -0.6f};
    append_light(preview);
  }
  std::copy(lo, lo + 3, scene->aabbMin);
  std::copy(hi, hi + 3, scene->aabbMax);
  scene->hasBounds = true;
  for (lusdview::DrawMaterialCPU &material : scene->materials) {
    if (!material.materialXNodeGraphJson.empty()) {
      // Match the orientation of the textures converted above. The bridge
      // flips only newly decoded images, before making any derived copies.
      lusdview::BakeMaterialXGraphTextures(&material, scene, flip_texture_rows);
    }
  }
  return true;
}

}  // namespace

bool BuildSharedDrawScene(
    const std::vector<Vec3> &base_colors,
    const std::vector<RTPreviewStats::MeshGeometry> &geos,
    const std::vector<ResolvedMat> &materials,
    const std::vector<Texture> &textures, const LightCache &lights,
    const std::string &asset_path, lusdview::DrawScene *scene,
    GpuTextureTarget texture_target) {
  return MakeDrawScene(base_colors, geos, materials, textures, lights,
                       asset_path, scene, texture_target);
}

template <class Tracer>
bool RunSharedRT(const char *backend, const Options &opt,
                 const std::vector<Vec3> &base_colors,
                 std::vector<RTPreviewStats::MeshGeometry> &geos,
                 const std::vector<ResolvedMat> &materials,
                 const std::vector<Texture> &textures,
                 const LightCache &lights,
                 const CameraFrame &camera, int height,
                 const std::vector<EllipseSceneChunk>* ellipses = nullptr,
                 MixedGsplatFrame* mixed = nullptr) {
  lusdview::DrawScene scene;
  const std::string asset_scene = opt.asset_base_dir.empty()
                                      ? opt.input
                                      : opt.asset_base_dir + "/scene.usda";
  if (!BuildSharedDrawScene(base_colors, geos, materials, textures, lights,
                            asset_scene, &scene, GpuTextureTarget::SharedRayTracer) &&
      !(geos.empty() && ellipses && !ellipses->empty())) {
    std::cerr << backend << " RT scene conversion failed.\n";
    return false;
  }
  if (ellipses && !ellipses->empty()) {
    if (scene.materials.empty()) scene.materials.emplace_back();
    if (!scene.hasBounds) {
      std::fill(scene.aabbMin, scene.aabbMin+3, std::numeric_limits<float>::max());
      std::fill(scene.aabbMax, scene.aabbMax+3, -std::numeric_limits<float>::max());
    }
    for (const auto& chunk : *ellipses) {
      lusdview::DrawPointsCPU points;
      SetIdentity(points.world);
      points.gaussian = true;
      points.previewAlbedo=opt.scene_preview_albedo;
      points.materialId = 0;
      points.purpose = "default";
      points.points = chunk.centers;
      points.ellipseRadii = chunk.radii;
      points.ellipseNormals = chunk.normals;
      points.ellipseMajorAxes = chunk.major_axes;
      for (size_t i=0;i<chunk.count;++i) {
        const Vec3 color = chunk.info[i].base_color;
        points.colors.insert(points.colors.end(), {color.x,color.y,color.z});
        points.opacities.push_back(1.f);
        const float radius=std::max(chunk.radii[i*2],chunk.radii[i*2+1]);
        for(int k=0;k<3;++k) {
          scene.aabbMin[k]=std::min(scene.aabbMin[k],chunk.centers[i*3+size_t(k)]-radius);
          scene.aabbMax[k]=std::max(scene.aabbMax[k],chunk.centers[i*3+size_t(k)]+radius);
        }
      }
      scene.points.push_back(std::move(points));
    }
    scene.hasBounds=true;
    std::cerr << backend << " native Gaussian carriers: " << scene.points.size() << " chunk(s)\n";
  }
  if(opt.scene_preview_albedo)scene.lights.clear();
  Tracer tracer;
  std::string err;
#ifdef HAVE_CUDA_RT
  if constexpr (std::is_same_v<Tracer, lusdview::CudaRayTracer>) {
    if (const TracedVolumes* v = opt.traced_volumes.get()) {
      tracer.setLightVolumes(&v->volumes, v->lanes, v->max_events, LightVolumeKernelSource());
      Bounds b;
      if (scene.hasBounds) {
        b.lo = Vec3{scene.aabbMin[0], scene.aabbMin[1], scene.aabbMin[2]};
        b.hi = Vec3{scene.aabbMax[0], scene.aabbMax[1], scene.aabbMax[2]};
        b.valid = true;
      }
      ExpandBoundsByTracedVolumes(*v, &b);
      const float lo[3] = {b.lo.x, b.lo.y, b.lo.z}, hi[3] = {b.hi.x, b.hi.y, b.hi.z};
      std::copy(lo, lo + 3, scene.aabbMin);
      std::copy(hi, hi + 3, scene.aabbMax);
      scene.hasBounds = true;
    }
  }
#endif
  if (!tracer.init(&err)) {
    std::cerr << backend << " RT unavailable: " << err << "\n";
    return false;
  }
  tracer.setGsplatKernel(mixed != nullptr, opt.gsplat_srgb);
  if (!tracer.build(scene, scene.triangleCount, 0, &err,
                    opt.displace ? opt.displace_scale : 0.0f, nullptr, false, 0x3u,
                    mixed ? &mixed->data : nullptr)) {
    std::cerr << backend << " RT scene build failed: " << err << "\n";
    return false;
  }

  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height > 0 ? height : 540;
  const light3d::Vec3 eye{camera.origin.x, camera.origin.y, camera.origin.z};
  const light3d::Vec3 fwd{camera.forward.x, camera.forward.y, camera.forward.z};
  const light3d::Vec3 up{camera.up.x, camera.up.y, camera.up.z};
  const light3d::Mat4 view = light3d::lookAt(eye, eye + fwd, up);
  const light3d::Mat4 proj = CameraProjectionZeroOne(camera,static_cast<float>(w)/static_cast<float>(h));
  const light3d::Mat4 vp = proj * view;
  const light3d::Mat4 inv = vp.inverse();
  const float cam[3] = {camera.origin.x, camera.origin.y, camera.origin.z};
  const float light[3] = {0.5f, 0.8f, 0.6f};
  const float clear[3] = {opt.bg.x, opt.bg.y, opt.bg.z};
  const float scene_min[3] = {scene.aabbMin[0], scene.aabbMin[1], scene.aabbMin[2]};
  const float scene_extent[3] = {
      std::max(scene.aabbMax[0] - scene.aabbMin[0], 1.0e-6f),
      std::max(scene.aabbMax[1] - scene.aabbMin[1], 1.0e-6f),
      std::max(scene.aabbMax[2] - scene.aabbMin[2], 1.0e-6f)};
  if (opt.stats) {
    size_t graph_count = 0;
    size_t graph_nodes = 0;
    for (const lusdview::DrawMaterialCPU &material : scene.materials) {
      if (!material.materialXGraph.valid) continue;
      ++graph_count;
      graph_nodes += material.materialXGraph.nodes.size();
    }
    std::cerr << backend << " RT shared scene: materials="
              << scene.materials.size() << " textures=" << scene.textures.size()
              << " lights=" << scene.lights.size() << " graphs=" << graph_count
              << " graph_nodes=" << graph_nodes << "\n";
    std::cerr << backend << " RT camera origin=" << cam[0] << "," << cam[1]
              << "," << cam[2] << " forward=" << camera.forward.x << ","
              << camera.forward.y << "," << camera.forward.z
              << " up=" << camera.up.x << "," << camera.up.y << ","
              << camera.up.z << " clip=" << camera.znear << "," << camera.zfar
              << " bounds=["
              << scene.aabbMin[0] << "," << scene.aabbMin[1] << ","
              << scene.aabbMin[2] << "]-[" << scene.aabbMax[0] << ","
              << scene.aabbMax[1] << "," << scene.aabbMax[2] << "]\n";
  }
  lusdview::PathTraceSettings path_trace =
      opt.path_trace_quality == Options::PathTraceQuality::Final
          ? lusdview::PathTraceSettings::Final()
          : lusdview::PathTraceSettings::Interactive();
  path_trace.enabled = opt.path_trace;
  if (opt.path_trace_samples > 0) {
    path_trace.targetSamples = opt.path_trace_samples;
  }
  path_trace.maxDepth = opt.path_trace_max_depth;
  path_trace.russianRouletteDepth = opt.path_trace_rr_depth;
  path_trace.seed = opt.path_trace_seed;
  path_trace.maxSubsurfaceEvents = opt.path_trace_max_subsurface_events;
  path_trace.maxVolumeEvents = opt.path_trace_max_volume_events;
  path_trace.varianceThreshold = opt.path_trace_variance;
  path_trace.previewGlass = opt.path_trace_preview_glass;
  path_trace.sanitize();
  const int spp = path_trace.enabled && path_trace.targetSamples > 0
                      ? static_cast<int>(path_trace.targetSamples)
                      : std::max(1, opt.samples);
  std::vector<uint8_t> rgba;
  std::vector<float> linear_rgba;
  uint32_t rendered_samples = 0;
  const int segments = mixed && mixed->cameras.size() > 1 ? std::min(16, spp) : 1;
  std::vector<float> total;
  if (mixed) {
    path_trace.fireflyClamp = 0;
    path_trace.varianceThreshold = 0;
  }
  for (int segment = 0; segment < segments; ++segment) {
    auto segment_inv = inv, segment_vp = vp;
    float origin[3] = {cam[0], cam[1], cam[2]};
    auto settings = path_trace;
    const int samples = spp / segments + (segment < spp % segments ? 1 : 0);
    if (segments > 1) {
      float tau = (float(segment) + 0.5f) / float(segments);
      const auto key = LerpCameraFrame(mixed->cameras, tau);
      light3d::Vec3 eye_key{key.origin.x, key.origin.y, key.origin.z};
      light3d::Vec3 forward{key.forward.x, key.forward.y, key.forward.z};
      light3d::Vec3 up_key{key.up.x, key.up.y, key.up.z};
      segment_vp = CameraProjectionZeroOne(key, float(w) / float(h)) *
                   light3d::lookAt(eye_key, eye_key + forward, up_key);
      segment_inv = segment_vp.inverse();
      origin[0] = key.origin.x; origin[1] = key.origin.y; origin[2] = key.origin.z;
      tracer.setGsplatShutterSegment(tau, 1.0f / float(segments));
      settings.seed += uint32_t(segment);
      settings.targetSamples = uint32_t(samples);
    }
    uint32_t completed = 0;
    if (!tracer.trace(segment_inv.m, segment_vp.m, origin, light, clear,
                      opt.scene_preview_albedo ? 0.0f : 1.0f, 0, 1.0f,
                      scene_min, scene_extent, w, h, &rgba, &err,
                      samples, nullptr, settings.enabled ? &settings : nullptr,
                      settings.enabled ? &linear_rgba : nullptr,
                      settings.enabled ? &completed : nullptr)) {
      std::cerr << backend << " RT trace failed: " << err << "\n";
      return false;
    }
    rendered_samples += completed;
    if (segments > 1) {
      if (total.empty()) total.resize(linear_rgba.size());
      for (size_t i = 0; i < total.size(); ++i)
        total[i] += float(completed) * linear_rgba[i];
    }
  }
  if (!total.empty() && rendered_samples) {
    for (float& v : total) v /= float(rendered_samples);
    linear_rgba.swap(total);
  }
  if (path_trace.enabled) {
    if (!opt.linear_output.empty() &&
        !WriteLinearPathImage(opt.linear_output, linear_rgba, w, h)) return false;
    rgba = ToneMapLinear(linear_rgba, w, h, 1.0f);
  }
  lightusd::Image image;
  image.width = w;
  image.height = h;
  image.channels = 4;
  image.bpp = 8;
  if (mixed && path_trace.enabled && opt.output.size() >= 4 &&
      opt.output.substr(opt.output.size() - 4) == ".exr") {
    image.bpp = 32;
    image.format = lightusd::Image::PixelFormat::Float;
    image.data.resize(linear_rgba.size() * sizeof(float));
    std::memcpy(image.data.data(), linear_rgba.data(), image.data.size());
  } else {
    image.data = std::move(rgba);
  }
  lightusd::image::WriteOption write_opt;
  write_opt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto written = lightusd::image::WriteImageToFile(opt.output, image, write_opt);
  if (!written) {
    std::cerr << "Failed to write " << backend << " RT image: "
              << written.error() << "\n";
    return false;
  }
  ReportGpuMaterialGraphs(materials, scene);
  std::cerr << "backend: shared " << backend << " RT (" << tracer.deviceName()
            << ")";
  if (path_trace.enabled) std::cerr << ", path samples=" << rendered_samples;
  std::cerr << "\n";
  return true;
}

#ifdef HAVE_CUDA_RT
bool RunCudaSharedRT(const Options &opt,
                     const std::vector<Vec3> &base_colors,
                     std::vector<RTPreviewStats::MeshGeometry> &geos,
                     const std::vector<ResolvedMat> &materials,
                     const std::vector<Texture> &textures,
                     const LightCache &lights,
                     const CameraFrame &camera, int height,
                     const std::vector<EllipseSceneChunk>* ellipses) {
  return RunSharedRT<lusdview::CudaRayTracer>(
      "CUDA", opt, base_colors, geos, materials, textures, lights, camera,
      height, ellipses);
}
#endif

#ifdef HAVE_HIP
bool RunHipSharedRT(const Options &opt,
                    const std::vector<Vec3> &base_colors,
                    std::vector<RTPreviewStats::MeshGeometry> &geos,
                    const std::vector<ResolvedMat> &materials,
                    const std::vector<Texture> &textures,
                    const LightCache &lights,
                    const CameraFrame &camera, int height, MixedGsplatFrame* splats) {
  return RunSharedRT<lusdview::HipRayTracer>(
      "HIP", opt, base_colors, geos, materials, textures, lights, camera,
      height, nullptr, splats);
}
#endif

}  // namespace lusdr
#endif  // HAVE_CUDA_RT || HAVE_HIP
