// SPDX-License-Identifier: Apache-2.0
// lusdview -- API-neutral packing of the compute-BVH material/light/texture
// buffers that raytrace_swbvh.comp (and its native Slang port) read. Vulkan
// and D3D12 upload exactly these arrays; geometry comes from BuildHostScene /
// PackGeomProps / BuildGsplatGpuData (rt_scene_build.hh).
#pragma once

#include <cstddef>
#include <vector>

#include "gpu_scene.hh"
#include "rt_scene_build.hh"

namespace lusdview {

struct SwBvhMaterialData {
  std::vector<float> matRows;    // binding 3: 3 vec4 per material
  std::vector<float> lrtRows;    // binding 6: LightRT/OpenPBR rows per material
  std::vector<float> lightRows;  // binding 7: kRtLightParamFloats per light
  std::vector<float> graphRows;  // binding 22: kRtMaterialGraphFloats per material
  HostTextureTable textures;     // bindings 11-14 (texels/descs/matTex/params)
};

// The 12-float matRows entry for one material (baseColor+alpha,
// metallic/roughness/alphaMode/alphaCutoff, emissive+0).
void PackSwBvhMaterialRow(const DrawMaterialCPU& material, float* dst);

// Pack every buffer. Empty inputs get the same one-element placeholders the
// Vulkan host always uploaded (graphics APIs reject zero-size buffers), so
// each output vector is non-empty except textures.texels / textures.textures
// (callers substitute their own one-element dummies, as before).
void BuildSwBvhMaterialData(const std::vector<DrawMaterialCPU>& materials,
                            const std::vector<DrawTextureCPU>& textures,
                            const std::vector<DrawLightCPU>& lights,
                            size_t textureBudgetBytes, SwBvhMaterialData* out);

// True when a material's MaterialX graph needs the full graph interpreter
// variant (swbvh_*_full); otherwise the compact variant renders it.
bool MaterialsNeedFullRtShader(const std::vector<DrawMaterialCPU>& materials);

}  // namespace lusdview
