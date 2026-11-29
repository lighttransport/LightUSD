// SPDX-License-Identifier: Apache-2.0
#include "lmv.h"

#include <algorithm>
#include <memory>

#include "raster_surface.hh"

using lightusd::render_material::RasterGraphImage;
using lightusd::render_material::RasterSurfaceGraph;

struct lmv_metal_materials {
  const lmv_scene* scene = nullptr;
  std::vector<RasterGraphImage> images;
  RasterSurfaceGraph packed;
};

lmv_metal_materials* lmv_metal_materials_create(const lmv_scene* scene) {
  auto result = std::make_unique<lmv_metal_materials>();
  result->scene = scene;
  for (uint32_t i = 0; i < lmv_scene_texture_count(scene); ++i) {
    lmv_texture_view texture{};
    lmv_image_view image{};
    if (lmv_scene_texture(scene, i, &texture) != LMV_OK || texture.is_ptex ||
        texture.udim_tile_count != 0 || texture.image_id < 0 ||
        lmv_scene_image(scene, static_cast<uint32_t>(texture.image_id), &image) != LMV_OK)
      continue;
    // Uncompressed images use RGBA8Unorm. Compressed color formats decode sRGB
    // in the sampler when their authored color space is sRGB.
    const bool srgb = image.srgb != 0 &&
        (image.compressed_format == LMV_COMPRESSED_BC1 ||
         image.compressed_format == LMV_COMPRESSED_BC3 ||
         image.compressed_format == LMV_COMPRESSED_BC7);
    result->images.push_back({texture.asset_path ? texture.asset_path : "",
        image.resolved_path ? image.resolved_path : "", texture.image_id, srgb});
  }
  return result.release();
}

void lmv_metal_materials_destroy(lmv_metal_materials* materials) {
  delete materials;
}

void lmv_metal_material_compile(lmv_metal_materials* materials, uint32_t index,
                                lmv_metal_graph_view* out) {
  materials->packed = lightusd::render_material::BuildRasterSurfaceGraph(
      lmv_scene_material_surface_graph(materials->scene, index), materials->images,
      0x1fu, true);
  const auto& graph = materials->packed;
  out->rows = graph.rows.data();
  out->row_count = graph.rows.size();
  std::copy(graph.images.begin(), graph.images.end(), out->images);
  out->reason = graph.reason.c_str();
}

const char* lmv_metal_material_shader(void) {
  return lightusd::render_material::MetalRasterSurfaceShader();
}
