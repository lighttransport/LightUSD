// SPDX-License-Identifier: Apache-2.0
#pragma once
// FBX import (usdFBX, src/reader/fbx): meshes, materials/textures, skin
// clusters, blend shapes, skeleton and animation -> UsdGeom/UsdShade/UsdSkel
// layers. Also reads the skeleton and animation of an OBJ's
// skel_lib/skel_anim sidecar (skel-obj.md).
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "layer/layer.hh"
#include "reader/skel-author.hh"
#include "tydra/asset-import/import.hh"

namespace lightusd {

// A texture connected to a material property.
struct FBXTexture {
  std::string input;               // UsdPreviewSurface input ("diffuseColor", "normal", ...)
  std::string property;            // FBX material property ("DiffuseColor", ...)
  std::string relative, absolute;  // RelativeFilename / FileName (as written)
  std::shared_ptr<const std::vector<uint8_t>> embedded;  // Video Content
  std::string uv_set;              // UVSet ("" or "default": the first set)
  float scale[2] = {1, 1}, offset[2] = {0, 0};
  bool clamp = false, color = false;
};

struct FBXMaterial {
  std::string name;
  float diffuse[3] = {0.8f, 0.8f, 0.8f};
  float opacity = 1.0f;
  float emissive[3] = {0, 0, 0};
  bool has_metallic = false, has_roughness = false;
  float metallic = 0, roughness = 0.5f;
  std::vector<FBXTexture> maps;
};

struct FBXMesh {
  std::string name;
  // World space at bind time (xyz), or geometry space when `xform_times` is
  // set (an unskinned mesh whose node transform is animated).
  std::vector<float> points;
  std::vector<int32_t> counts, indices;
  std::vector<float> normals, uvs;  // face-varying tables
  std::vector<int32_t> normal_indices, uv_indices;
  // Further UV sets (the first one is uvs/uv_indices), and vertex colors.
  struct UVSet {
    std::string name;
    std::vector<float> values;
    std::vector<int32_t> indices;
  };
  std::string uv_name;  // name of the first set
  std::vector<UVSet> extra_uvs;
  std::vector<float> colors;  // rgba table
  std::vector<int32_t> color_indices;
  // Material per emitted face (index into FBXScene::materials, -1 none).
  std::vector<int32_t> face_materials;
  // Node transform animation (geometry -> world) at `xform_times`.
  std::vector<double> xform_times;
  std::vector<skel::Mat> xforms;
  std::vector<int32_t> joint_indices;  // influences per point
  std::vector<float> joint_weights;
  int32_t influences = 0;
  // Blend shape channels (FBX BlendShapeChannels). `name` is the channel token
  // (unique in the scene); offsets are in the world space of `points`.
  std::vector<skel::BlendShape> blend_shapes;
};

struct FBXScene {
  skel::Skeleton skeleton;
  bool has_animation = false;
  skel::Animation animation;
  std::vector<FBXMesh> meshes;
  std::vector<FBXMaterial> materials;
  // Unsupported or approximated features: (feature id, message).
  std::vector<std::pair<std::string, std::string>> unsupported;
};

// Parse FBX bytes (Y-up, meters). `take` selects an animation stack by name
// (empty: the first one). `with_meshes` = false reads only the skeleton and
// animation. `max_frames` bounds the sampled animation.
// `max_memory` bounds the parsed document, decoded arrays and the
// sampled/converted arrays; `max_depth` bounds node nesting.
bool ReadFBXScene(const uint8_t* data, size_t size, const std::string& take,
                  bool with_meshes, FBXScene* out, std::string* warn, std::string* err,
                  size_t max_frames = 100000, size_t max_memory = SIZE_MAX,
                  size_t max_depth = 64);

std::shared_ptr<Layer> LoadFBXLayerFromMemory(const std::string& source, const uint8_t* data,
                                              size_t size,
                                              const tydra::import_asset::Options& options,
                                              std::string* warn, std::string* err);
std::shared_ptr<Layer> LoadFBXLayerFromFile(const std::string& source,
                                            const tydra::import_asset::Options& options,
                                            std::string* warn, std::string* err);

}  // namespace lightusd
