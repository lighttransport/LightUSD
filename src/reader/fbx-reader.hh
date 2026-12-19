// SPDX-License-Identifier: Apache-2.0
#pragma once
// FBX import (usdFBX, src/reader/fbx): meshes (instanced when shared),
// materials/textures, skin clusters, blend shapes, skeleton, cameras, lights
// and animation stacks -> UsdGeom/UsdShade/UsdSkel/UsdLux layers. Also reads the skeleton and animation of an OBJ's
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
  std::string channel;  // scalar maps: "" (red) or "m" (alpha)
};

struct FBXMaterial {
  std::string name;
  float diffuse[3] = {0.8f, 0.8f, 0.8f};
  float opacity = 1.0f;
  float emissive[3] = {0, 0, 0};
  bool has_metallic = false, has_roughness = false;
  float metallic = 0, roughness = 0.5f;
  bool has_clearcoat = false, has_ior = false;
  float clearcoat = 0, clearcoat_roughness = 0.01f, ior = 1.5f;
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
  // Further vertex color sets (the first one is colors/color_indices).
  struct ColorSet {
    std::string name;
    std::vector<float> values;  // rgba
    std::vector<int32_t> indices;
  };
  std::string color_name;  // name of the first set
  std::vector<ColorSet> extra_colors;
  // Instancing: geometry shared by several models is read once into a
  // prototype mesh (`prototype` true, points in geometry space); each model
  // is then an FBXMesh with `instance_of` (index of the prototype) and only
  // a name and its geometry -> world transform (xforms, one sample when
  // static).
  bool prototype = false;
  int instance_of = -1;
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

// UsdGeomCamera. `xforms` (camera -> world, USD camera axes: looking down
// -Z, +Y up; meters) has one sample when static.
struct FBXCamera {
  std::string name;
  bool ortho = false;
  float focal_length = 50;                          // mm
  float aperture[2] = {36, 24}, offset[2] = {0, 0};  // mm (ortho: tenths of meters)
  float clipping[2] = {0.1f, 1000};                  // meters
  std::vector<double> xform_times;
  std::vector<skel::Mat> xforms;
};

// UsdLux light; `xforms` as for cameras (lights emit along -Z).
struct FBXLight {
  std::string name;
  std::string type;  // SphereLight, DistantLight, RectLight, DiskLight
  float color[3] = {1, 1, 1};
  float intensity = 1;
  bool point = false;   // SphereLight treatAsPoint
  bool shaping = false;  // spot: ShapingAPI cone
  float cone_angle = 90, cone_softness = 0;  // degrees (half angle), [0, 1]
  bool shadow = true;
  std::vector<double> xform_times;
  std::vector<skel::Mat> xforms;
};

// A further animation stack (the first one is FBXScene::animation and the
// transforms sampled into meshes/cameras/lights). Node transforms are
// sampled per target: `xforms[t]` for FBXScene::targets[t].
struct FBXTake {
  std::string name;
  bool has_skel = false;  // joint or blend shape channels (`animation`)
  skel::Animation animation;
  std::vector<double> times;
  std::vector<std::vector<skel::Mat>> xforms;
};

struct FBXScene {
  skel::Skeleton skeleton;
  bool has_animation = false;
  skel::Animation animation;
  std::vector<FBXMesh> meshes;
  std::vector<FBXMaterial> materials;
  std::vector<FBXCamera> cameras;
  std::vector<FBXLight> lights;
  // Animated node targets: (kind, index) with kind 0 mesh, 1 camera, 2 light.
  std::vector<std::pair<int, size_t>> targets;
  std::vector<FBXTake> takes;
  // Unsupported or approximated features: (feature id, message).
  std::vector<std::pair<std::string, std::string>> unsupported;
};

// Parse FBX bytes (Y-up, meters). `take` selects an animation stack by name
// (empty: the first one); with `all_takes` the other stacks are read into
// FBXScene::takes. `with_meshes` = false reads only the skeleton and
// animation. `max_frames` bounds the sampled animation.
// `max_memory` bounds the parsed document, decoded arrays and the
// sampled/converted arrays; `max_depth` bounds node nesting.
bool ReadFBXScene(const uint8_t* data, size_t size, const std::string& take,
                  bool with_meshes, FBXScene* out, std::string* warn, std::string* err,
                  size_t max_frames = 100000, size_t max_memory = SIZE_MAX,
                  size_t max_depth = 64, bool all_takes = false);

std::shared_ptr<Layer> LoadFBXLayerFromMemory(const std::string& source, const uint8_t* data,
                                              size_t size,
                                              const tydra::import_asset::Options& options,
                                              std::string* warn, std::string* err);
std::shared_ptr<Layer> LoadFBXLayerFromFile(const std::string& source,
                                            const tydra::import_asset::Options& options,
                                            std::string* warn, std::string* err);

}  // namespace lightusd
