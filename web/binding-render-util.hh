// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "binding-core-common.hh"
#include "tydra/render-data.hh"

namespace tr = lightusd::tydra;
namespace lightusd::web_core {
std::array<double, 16> MatrixToArray(const tr::Matrix4& m);
const char* LightTypeName(tr::LightType type);
uint32_t ChunkedU32At(const tr::UInt32Chunked& values, size_t i,
                      uint32_t fallback = 0);
const tr::RenderTexture* TextureAt(const tr::RenderScene& scene, int32_t id);
std::string TexturePath(const tr::RenderScene& scene, const tr::ShaderParam& p);
std::string MaterialKey(const tr::RenderScene& scene, int32_t material_id);
const char* RenderMaterialShaderTypeName(tr::RenderMaterial::ShaderType type);
std::string ShaderParamJson(const tr::RenderScene& scene,
                            const tr::ShaderParam& p);
std::string RenderMaterialJson(const tr::RenderScene& scene,
                               const tr::RenderMaterial& mat);
size_t AnimationComponentCount(const tr::AnimationChannel& channel);
int AnimationTargetNodeCount(const tr::AnimationClip& clip);
}  // namespace lightusd::web_core
