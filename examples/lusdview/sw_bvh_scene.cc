// SPDX-License-Identifier: Apache-2.0
#include "sw_bvh_scene.hh"

#include <algorithm>

#include "lightrt_mtlx_bridge.hh"

namespace lusdview {

void PackSwBvhMaterialRow(const DrawMaterialCPU& material, float* dst) {
  dst[0] = material.baseColor[0];
  dst[1] = material.baseColor[1];
  dst[2] = material.baseColor[2];
  dst[3] = material.alpha;
  dst[4] = material.metallic;
  dst[5] = material.roughness;
  dst[6] = static_cast<float>(material.alphaMode);
  dst[7] = material.alphaCutoff;
  dst[8] = material.emissive[0];
  dst[9] = material.emissive[1];
  dst[10] = material.emissive[2];
  dst[11] = 0.0f;
}

void BuildSwBvhMaterialData(const std::vector<DrawMaterialCPU>& materials,
                            const std::vector<DrawTextureCPU>& textures,
                            const std::vector<DrawLightCPU>& lights,
                            size_t textureBudgetBytes, SwBvhMaterialData* out) {
  *out = SwBvhMaterialData{};
  out->matRows.assign(materials.size() * 12, 0.0f);
  out->lrtRows.assign(materials.size() * kLightRtOpenPBRFloats, 0.0f);
  for (size_t i = 0; i < materials.size(); ++i) {
    PackSwBvhMaterialRow(materials[i], &out->matRows[i * 12]);
    PackLightRtOpenPBR(materials[i], &out->lrtRows[i * kLightRtOpenPBRFloats]);
  }
  if (out->matRows.empty()) out->matRows.assign(12, 0.0f);
  if (out->lrtRows.empty()) out->lrtRows.assign(kLightRtOpenPBRFloats, 0.0f);

  HostTextureTable& table = out->textures;
  BuildHostTextureTable(textures, materials, &table, &lights, textureBudgetBytes);
  out->graphRows.assign(materials.size() * kRtMaterialGraphFloats, 0.0f);
  for (size_t i = 0; i < materials.size(); ++i) {
    // UsdPreviewSurface slots become image routes, as in rt_scene_build.cc.
    DrawMaterialCPU routed = materials[i];
    RouteSemanticTextures(&routed, /*keepNativeSlots=*/true);
    PackMaterialXGraphRuntime(routed, &out->graphRows[i * kRtMaterialGraphFloats],
                              &table.sourceToTable);
  }
  if (out->graphRows.empty()) out->graphRows.assign(1, 0.0f);

  const auto mapEnvmap = [&](int sourceId) -> int {
    return (sourceId >= 0 &&
            static_cast<size_t>(sourceId) < table.sourceToTable.size())
               ? table.sourceToTable[static_cast<size_t>(sourceId)]
               : -1;
  };
  out->lightRows.assign(lights.size() * kRtLightParamFloats, 0.0f);
  for (size_t i = 0; i < lights.size(); ++i)
    PackRtLightParams(lights[i], mapEnvmap(lights[i].envmapTexture),
                      &out->lightRows[i * kRtLightParamFloats]);
  if (out->lightRows.empty()) {
    out->lightRows.assign(kRtLightParamFloats, 0.0f);
    out->lightRows[0] = 9.0f;  // invalid sentinel; shader falls back to its headlight
  }
  if (table.matTex.empty()) table.matTex.assign(kRtMaterialTexSlots, -1);
  if (table.matTexParam.empty())
    table.matTexParam.assign(kRtMaterialTextureParamFloats, 0.0f);
}

bool MaterialsNeedFullRtShader(
    const std::vector<DrawMaterialCPU>& materials) {
  return std::any_of(materials.begin(), materials.end(),
                     [](const DrawMaterialCPU& m) {
    const MaterialXGraphRuntimeCPU& graph = m.materialXGraph;
    if (graph.nodes.empty()) return false;
    auto constantOnly = [&](auto&& self, int index) -> bool {
      if (index < 0 || static_cast<size_t>(index) >= graph.nodes.size())
        return false;
      const MaterialXGraphNodeCPU& node =
          graph.nodes[static_cast<size_t>(index)];
      if (node.op == MaterialXGraphOpCPU::Constant) return true;
      return node.op == MaterialXGraphOpCPU::Convert &&
             self(self, node.input[0]);
    };
    // The compact shader evaluates all semantic texture lanes plus directly
    // connected image/tiledimage nodes (and normalmap(image)).  Procedural or
    // arithmetic graphs still promote transactionally to the full interpreter.
    for (int route = 0; route < MaterialXGraphRuntimeCPU::kOutputCount;
         ++route) {
      int nodeIndex = graph.output[route];
      if (nodeIndex < 0) continue;
      // Constant graph lanes are already baked into DrawMaterialCPU. They do
      // not require the large runtime MaterialX interpreter on Vulkan.
      if (constantOnly(constantOnly, nodeIndex)) continue;
      const bool compactRoute = route <= 5 || route == 10 ||
                                (route >= 13 && route <= 15) || route == 19;
      if (!compactRoute || static_cast<size_t>(nodeIndex) >= graph.nodes.size())
        return true;
      const MaterialXGraphNodeCPU* node =
          &graph.nodes[static_cast<size_t>(nodeIndex)];
      if (route == 5 && node->op == MaterialXGraphOpCPU::NormalMap) {
        nodeIndex = node->input[0];
        if (nodeIndex < 0 || static_cast<size_t>(nodeIndex) >= graph.nodes.size())
          return true;
        node = &graph.nodes[static_cast<size_t>(nodeIndex)];
      }
      // An image's UV input (slot 1) wired to a plain set-0 texcoord node is
      // the default UV the compact shader already samples with (USD exports
      // such as StandardShaderBall's walls wire image.texcoord explicitly).
      auto defaultUv = [&](int uv) {
        if (uv < 0) return true;
        if (static_cast<size_t>(uv) >= graph.nodes.size()) return false;
        const MaterialXGraphNodeCPU& t = graph.nodes[static_cast<size_t>(uv)];
        return t.op == MaterialXGraphOpCPU::Texcoord && t.input[0] < 0 &&
               t.input[1] < 0 && t.input[2] < 0 && t.value[2][2] == 0.0f;
      };
      if ((node->op != MaterialXGraphOpCPU::Image &&
           node->op != MaterialXGraphOpCPU::TiledImage) ||
          node->textureId < 0 || node->input[0] >= 0 ||
          !defaultUv(node->input[1]) || node->input[2] >= 0)
        return true;
    }
    return false;
  });
}

}  // namespace lusdview
