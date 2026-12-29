// SPDX-License-Identifier: Apache-2.0
// Internal render-converter scene-assembly helpers.
#ifndef LIGHTUSD_TYDRA_RENDER_CONVERTER_ASSEMBLY_HH_
#define LIGHTUSD_TYDRA_RENDER_CONVERTER_ASSEMBLY_HH_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "resource-limits.hh"

namespace lightusd {
class Stage;
class UsdPrim;
}  // namespace lightusd

namespace lightusd { namespace tydra {
class RenderScene;
struct ConversionDiagnostic;
struct RenderMesh;
struct RenderPointInstancer;
struct Skeleton;
// Shared by the retained and streaming conversion drivers.
void NormalizeConversionDiagnostics(std::vector<ConversionDiagnostic>* diagnostics);
void AppendDegradationDiagnostics(RenderScene* scene);

void AssignNodeDataId(RenderScene* scene, const std::string& prim_path,
                      int32_t data_id);
// Fills an empty skeleton->animation_source_path from the nearest ancestor of
// `prim`, up to its SkelRoot, that authors skel:animationSource (UsdSkel
// binding inheritance).
void InheritSkeletonAnimationSource(const ::lightusd::Stage& stage,
                                    const ::lightusd::UsdPrim& prim,
                                    Skeleton* skeleton);
void ResolveSkeletalAnimationTargets(RenderScene* scene);

// Binds skinned meshes to converted skeletons. Keeps its own copy of the joint
// names, so it stays usable after the skeletons moved to a scene sink.
class SkinBindingResolver {
 public:
  explicit SkinBindingResolver(const std::vector<Skeleton>& skeletons);
  // Sets mesh->skin->skeleton_id and rewrites mesh-local (`skel:joints`) joint
  // indices into skeleton joint order.
  void Resolve(RenderMesh* mesh,
               const std::function<void(std::string)>& warn) const;

 private:
  struct Joint {
    std::string path;
    std::string name;
  };
  struct Entry {
    std::string prim_path;
    std::vector<Joint> joints;
    std::unordered_map<std::string, int32_t> joint_by_path;
  };
  std::vector<Entry> skeletons_;
  std::unordered_map<std::string, int32_t> skeleton_by_path_;
};

// Bounds the expansion of PointInstancers nested inside prototypes. Shared by
// all instancers of a scene: nesting multiplies instance counts.
struct NestedInstanceLimit {
  size_t remaining = ::lightusd::ResourceLimits::kDefaultRenderRecords;
  bool exceeded = false;     // some nested instances were left out
  bool unsupported = false;  // a nested instancer is cyclic or has no transforms
};
// Collects the meshes under every prototype. A PointInstancer inside a
// prototype contributes its prototypes' meshes once per visible instance, so
// all instancers must already be in scene->point_instancers.
void ResolvePointInstancerPrototypeBindings(
    RenderScene* scene, RenderPointInstancer* instancer,
    NestedInstanceLimit* nested_limit = nullptr);
// False when the scene would hold more than `max_draws` draws; the rest of the
// instancer's draws are left out.
bool AppendPointInstanceDraws(
    int32_t instancer_id, RenderPointInstancer* instancer, RenderScene* scene,
    size_t max_draws = (std::numeric_limits<size_t>::max)());
}}  // namespace lightusd::tydra
#endif
