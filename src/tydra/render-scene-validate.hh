// SPDX-License-Identifier: Apache-2.0
// Pure RenderScene consistency verifier (no USD, no I/O).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "render-data.hh"

namespace lightusd { namespace tydra {

enum class SceneIssueCode : uint8_t {
  RootNodeOutOfRange = 0,
  DuplicateRootNode,
  NodeParentOutOfRange,
  NodeChildOutOfRange,
  NodeParentChildMismatch,
  NodeDataOutOfRange,
  NodeTypeDataMismatch,
  NodeInstancePrototypeMissing,
  PathMapOutOfRange,
  PathMapPathMismatch,
  MaterialOutOfRange,
  SkinSkeletonOutOfRange,
  SkinSizeMismatch,
  BlendShapeSizeMismatch,
  BlendShapeSparseIndexOutOfRange,
  PointInstancerOutOfRange,
  PointInstanceDrawOutOfRange,
  TextureImageOutOfRange,
  UdimTileOutOfRange,
  AnimationTargetOutOfRange,
  SkeletonJointOutOfRange,
  SkeletonJointParentChildMismatch,
  VolumeMaterialOutOfRange,
  MeshInvariant,
  ParticleFieldArraySize,
  LightInvalid,
  CameraInvalid,
  VolumeExtentInvalid,
};

struct SceneIssue {
  SceneIssueCode code = SceneIssueCode::NodeDataOutOfRange;
  std::string path;
  std::string message;
};

struct RenderSceneValidation {
  bool ok = true;
  std::vector<SceneIssue> issues;
};

bool IndexInRange(size_t index, size_t count) noexcept;

// Checks root/nodes, type↔data linkage, parent/children, instancing/prototype
// references, path maps, material/skin/blend-shape indices, point-instancer
// draws, textures/images, animation targets and skeleton joints. Total.
RenderSceneValidation ValidateRenderScene(const RenderScene& scene);

}} // namespace lightusd::tydra
