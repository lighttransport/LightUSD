// SPDX-License-Identifier: Apache-2.0
#include "core/stable-sort.hh"
#include "render-data.hh"
#include "scene-access.hh"
#include "render-converter-assembly.hh"
#include <limits>
#include <unordered_set>
#include <utility>
#include <vector>
namespace lightusd { namespace tydra {
void NormalizeConversionDiagnostics(std::vector<ConversionDiagnostic>* diagnostics) {
  ::lightusd::detail::StableSort(*diagnostics, [](const auto& a, const auto& b) {
    if (a.prim_path != b.prim_path) return a.prim_path < b.prim_path;
    if (a.disposition != b.disposition) return a.disposition < b.disposition;
    return a.message < b.message;
  });
}

void AppendDegradationDiagnostics(RenderScene* scene) {
  for (const auto& unsupported : scene->unsupported_renderables) {
    scene->conversion_diagnostics.push_back({
        ConversionDisposition::PreservedUnsupported, unsupported.prim_path,
        unsupported.reason});
  }
  for (const auto& material : scene->materials) {
    if (material.default_fallback && material.diagnostics.empty()) {
      scene->conversion_diagnostics.push_back({
          ConversionDisposition::Approximated, material.prim_path,
          "material uses a fallback surface"});
    }
    for (const auto& diagnostic : material.diagnostics) {
      scene->conversion_diagnostics.push_back({
          (material.default_fallback || material.mdl_config.approximated)
              ? ConversionDisposition::Approximated
              : ConversionDisposition::PreservedUnsupported,
          material.prim_path, diagnostic.message});
    }
  }
}

void AssignNodeDataId(RenderScene* scene,
                      const std::string& prim_path,
                      int32_t data_id) {
  if (!scene) return;
  const auto node_it = scene->node_by_path.find(prim_path);
  if (node_it == scene->node_by_path.end()) return;
  const int32_t node_id = node_it->second;
  if (node_id < 0 || static_cast<size_t>(node_id) >= scene->nodes.size()) return;
  scene->nodes[static_cast<size_t>(node_id)].data_id = data_id;
}

namespace {
std::string LeafNameFromJointPath(const std::string& path) {
  size_t pos = path.rfind('/');
  if (pos == std::string::npos) return path;
  if (pos + 1 >= path.size()) return "";
  return path.substr(pos + 1);
}

// `Joint` is SkeletonJoint or SkinBindingResolver's name-only copy.
template <typename Joint>
bool JointTokenMatches(const Joint& joint, const std::string& token) {
  if (token.empty()) return false;
  if (joint.path == token || joint.name == token) return true;
  if (LeafNameFromJointPath(joint.path) == token) return true;
  if (joint.path.size() > token.size() &&
      joint.path.compare(joint.path.size() - token.size(), token.size(),
                         token) == 0) {
    const size_t sep = joint.path.size() - token.size();
    return sep == 0 || joint.path[sep - 1] == '/';
  }
  return false;
}

using JointIndexLookup = std::unordered_map<std::string, int32_t>;

JointIndexLookup BuildJointIndexLookup(const Skeleton& skeleton) {
  JointIndexLookup lookup;
  lookup.reserve(skeleton.joints.size() * 3);
  for (size_t i = 0; i < skeleton.joints.size(); ++i) {
    const SkeletonJoint& joint = skeleton.joints[i];
    const int32_t index = static_cast<int32_t>(i);
    lookup.emplace(joint.path, index);
    lookup.emplace(joint.name, index);
    lookup.emplace(LeafNameFromJointPath(joint.path), index);
  }
  return lookup;
}

int32_t FindJointIndex(const Skeleton& skeleton,
                       const JointIndexLookup& lookup,
                       const std::string& token) {
  const auto exact = lookup.find(token);
  if (exact != lookup.end()) return exact->second;
  // Preserve support for relative multi-segment tokens. This uncommon path
  // keeps the original matching semantics without penalizing exact paths and
  // leaf names used by ordinary UsdSkel exports.
  for (size_t i = 0; i < skeleton.joints.size(); ++i) {
    if (JointTokenMatches(skeleton.joints[i], token)) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}
}  // namespace

void InheritSkeletonAnimationSource(const Stage& stage, const UsdPrim& prim,
                                    Skeleton* skeleton) {
  if (!skeleton || !skeleton->animation_source_path.empty()) return;
  for (UsdPrim anc = GetParent(stage, prim); anc.IsValid();
       anc = GetParent(stage, anc)) {
    const std::vector<::lightusd::Path>* sources =
        anc.GetRelationship("skel:animationSource");
    if (sources && !sources->empty()) {
      skeleton->animation_source_path = sources->front().str();
      return;
    }
    if (::lightusd::tydra::IsSkelRoot(anc)) return;
  }
}

void ResolveSkeletalAnimationTargets(RenderScene* scene) {
  if (!scene) return;
  std::vector<JointIndexLookup> joint_lookups;
  joint_lookups.reserve(scene->skeletons.size());
  std::unordered_map<std::string, std::vector<int32_t>> skeletons_by_source;
  for (size_t si = 0; si < scene->skeletons.size(); ++si) {
    const Skeleton& skeleton = scene->skeletons[si];
    joint_lookups.push_back(BuildJointIndexLookup(skeleton));
    if (!skeleton.animation_source_path.empty()) {
      skeletons_by_source[skeleton.animation_source_path].push_back(
          static_cast<int32_t>(si));
    }
  }
  for (size_t ai = 0; ai < scene->animations.size(); ++ai) {
    AnimationClip& clip = scene->animations[ai];
    const int32_t animation_id = static_cast<int32_t>(ai);
    const auto bound = skeletons_by_source.find(clip.prim_path);
    for (AnimationChannel& channel : clip.channels) {
      if (!channel.is_skeletal) continue;

      int32_t skeleton_id = -1;
      if (bound != skeletons_by_source.end()) {
        // Several skeletons may share one animation source. The channel
        // records the first; every one of them gets the clip.
        skeleton_id = bound->second.front();
        for (int32_t si : bound->second) {
          scene->skeletons[static_cast<size_t>(si)].animation_id = animation_id;
        }
      } else if (!channel.joint_order.empty()) {
        // No skeleton names this clip. Guess by joint names, but only for a
        // skeleton that names no source itself and has no clip yet.
        size_t best_matches = 0;
        for (size_t si = 0; si < scene->skeletons.size(); ++si) {
          const Skeleton& skel = scene->skeletons[si];
          if (!skel.animation_source_path.empty() ||
              (skel.animation_id >= 0 && skel.animation_id != animation_id)) {
            continue;
          }
          size_t matches = 0;
          for (const std::string& token : channel.joint_order) {
            if (FindJointIndex(skel, joint_lookups[si], token) >= 0) ++matches;
          }
          if (matches > best_matches) {
            best_matches = matches;
            skeleton_id = static_cast<int32_t>(si);
          }
        }
        if (skeleton_id >= 0) {
          scene->skeletons[static_cast<size_t>(skeleton_id)].animation_id =
              animation_id;
        }
      }

      channel.target_skeleton = skeleton_id;
      channel.joint_remap.clear();
      if (skeleton_id < 0) continue;
      const Skeleton& skel = scene->skeletons[static_cast<size_t>(skeleton_id)];
      const JointIndexLookup& lookup =
          joint_lookups[static_cast<size_t>(skeleton_id)];
      channel.target_skeleton_path = skel.prim_path;
      channel.joint_remap.reserve(channel.joint_order.size());
      for (const std::string& token : channel.joint_order) {
        channel.joint_remap.push_back(FindJointIndex(skel, lookup, token));
      }
    }
  }
}

SkinBindingResolver::SkinBindingResolver(
    const std::vector<Skeleton>& skeletons) {
  skeletons_.resize(skeletons.size());
  skeleton_by_path_.reserve(skeletons.size());
  for (size_t si = 0; si < skeletons.size(); ++si) {
    const Skeleton& skeleton = skeletons[si];
    Entry& entry = skeletons_[si];
    entry.prim_path = skeleton.prim_path;
    skeleton_by_path_[skeleton.prim_path] = static_cast<int32_t>(si);
    entry.joints.reserve(skeleton.joints.size());
    entry.joint_by_path.reserve(skeleton.joints.size());
    for (size_t ji = 0; ji < skeleton.joints.size(); ++ji) {
      const SkeletonJoint& joint = skeleton.joints[ji];
      entry.joints.push_back({joint.path, joint.name});
      const std::string& key = joint.path.empty() ? joint.name : joint.path;
      if (!key.empty()) {
        entry.joint_by_path.emplace(key, static_cast<int32_t>(ji));
      }
    }
  }
}

void SkinBindingResolver::Resolve(
    RenderMesh* mesh, const std::function<void(std::string)>& warn) const {
  if (!mesh || !mesh->skin || mesh->skin->skeleton_path.empty()) return;
  RenderMesh::SkinBinding& skin = *mesh->skin;
  const auto bound = skeleton_by_path_.find(skin.skeleton_path);
  if (bound != skeleton_by_path_.end()) skin.skeleton_id = bound->second;
  if (skin.mesh_joint_order.empty() || skin.skeleton_id < 0 ||
      static_cast<size_t>(skin.skeleton_id) >= skeletons_.size()) {
    return;
  }

  // Mesh-local `skel:joints`: jointIndices index into the mesh's own
  // (subset/permuted) joint list — remap them onto the skeleton's joint
  // order. Unmatched tokens zero the influence weight rather than
  // silently deforming by joint 0.
  const Entry& skeleton = skeletons_[static_cast<size_t>(skin.skeleton_id)];
  std::vector<int32_t> remap(skin.mesh_joint_order.size(), -1);
  bool identity = true;
  for (size_t k = 0; k < skin.mesh_joint_order.size(); ++k) {
    const std::string& token = skin.mesh_joint_order[k];
    const auto it = skeleton.joint_by_path.find(token);
    if (it != skeleton.joint_by_path.end()) {
      remap[k] = it->second;
    } else {
      for (size_t ji = 0; ji < skeleton.joints.size(); ++ji) {
        if (JointTokenMatches(skeleton.joints[ji], token)) {
          remap[k] = static_cast<int32_t>(ji);
          break;
        }
      }
    }
    if (remap[k] != static_cast<int32_t>(k)) identity = false;
    if (remap[k] < 0 && warn) {
      warn("Mesh " + mesh->prim_path + " skel:joints token '" + token +
           "' not found in skeleton " + skeleton.prim_path);
    }
  }
  if (identity) return;
  const size_t n = skin.joint_indices.size();
  for (size_t k = 0; k < n; ++k) {
    const uint16_t local = skin.joint_indices[k];
    const int32_t target = local < remap.size() ? remap[local] : -1;
    if (target >= 0 && target <= 65535) {
      skin.joint_indices.mutable_at(k) = static_cast<uint16_t>(target);
    } else {
      skin.joint_indices.mutable_at(k) = 0;
      if (k < skin.joint_weights.size()) {
        skin.joint_weights.mutable_at(k) = 0.0f;
      }
    }
  }
}

namespace {
Matrix4 MulMatrix4(const Matrix4& a, const Matrix4& b) {
  Matrix4 r;
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      r.m[i * 4 + j] =
          a.m[i * 4 + 0] * b.m[0 * 4 + j] +
          a.m[i * 4 + 1] * b.m[1 * 4 + j] +
          a.m[i * 4 + 2] * b.m[2 * 4 + j] +
          a.m[i * 4 + 3] * b.m[3 * 4 + j];
    }
  }
  return r;
}

// A PointInstancer being expanded and the scope it was found in (-1 = none).
struct InstancerScope {
  const RenderPointInstancer* instancer;
  int32_t parent;
};

// A subtree to collect: a prototype root placed by one instance.
struct PendingPrototype {
  int32_t node_id;
  Matrix4 parent;
  int32_t scope;
};

// Queues the visible instances of the PointInstancer at `node`, found while
// collecting `scope`.
void QueueNestedInstances(const RenderScene& scene, const SceneNode& node,
                          const Matrix4& relative, int32_t scope,
                          std::vector<InstancerScope>* scopes,
                          std::vector<PendingPrototype>* pending,
                          NestedInstanceLimit* limit) {
  if (node.data_id < 0 ||
      static_cast<size_t>(node.data_id) >= scene.point_instancers.size()) {
    return;  // failed to convert; reported there
  }
  const RenderPointInstancer& inner =
      scene.point_instancers[static_cast<size_t>(node.data_id)];
  if (!inner.valid || inner.instance_count() == 0) return;
  bool cyclic = false;
  for (int32_t s = scope; s >= 0; s = (*scopes)[static_cast<size_t>(s)].parent) {
    cyclic = cyclic || (*scopes)[static_cast<size_t>(s)].instancer == &inner;
  }
  const size_t count = inner.proto_indices.size();
  if (cyclic || count == 0 || inner.transforms.size() < count) {
    limit->unsupported = true;
    return;
  }
  if (count > limit->remaining) {
    limit->exceeded = true;
    return;
  }
  // Charged per instance, visible or not, so a scan that emits nothing is
  // bounded as well.
  limit->remaining -= count;

  std::vector<int32_t> roots;
  roots.reserve(inner.prototype_paths.size());
  for (const std::string& path : inner.prototype_paths) {
    const auto it = scene.node_by_path.find(path);
    roots.push_back(it == scene.node_by_path.end() ? -1 : it->second);
  }
  scopes->push_back(InstancerScope{&inner, scope});
  const int32_t inner_scope = static_cast<int32_t>(scopes->size() - 1);
  // Reversed: `pending` is a stack and instance order is observable.
  for (size_t i = count; i-- > 0;) {
    if (i < inner.instance_visible.size() && !inner.instance_visible[i]) {
      continue;
    }
    const int32_t proto = inner.proto_indices[i];
    if (proto < 0 || static_cast<size_t>(proto) >= roots.size()) continue;
    pending->push_back(
        PendingPrototype{roots[static_cast<size_t>(proto)],
                         MulMatrix4(inner.transforms[i], relative),
                         inner_scope});
  }
}

// `scopes` starts with the instancer that owns the prototype.
void CollectMeshIdsUnderNode(const RenderScene& scene,
                             int32_t node_id,
                             const RenderPointInstancer* owner,
                             NestedInstanceLimit* limit,
                             std::vector<int32_t>* out_ids,
                             std::vector<Matrix4>* out_transforms) {
  // Iterative pre-order traversal. A malformed/cyclic node graph must not
  // recurse forever or exhaust the native stack; the visited set also makes a
  // shared subtree contribute each mesh only once per placed prototype.
  struct PendingNode {
    int32_t node_id;
    Matrix4 parent;
  };
  std::vector<InstancerScope> scopes{InstancerScope{owner, -1}};
  std::vector<PendingPrototype> pending{
      PendingPrototype{node_id, Matrix4::Identity(), 0}};
  std::vector<PendingNode> stack;

  while (!pending.empty()) {
    const PendingPrototype prototype = pending.back();
    pending.pop_back();
    stack.push_back(PendingNode{prototype.node_id, prototype.parent});
    std::unordered_set<int32_t> visited;
    while (!stack.empty()) {
      const PendingNode current = stack.back();
      stack.pop_back();
      // The queue charged one unit per nested instance, which covers its root.
      // Charge the rest of the subtree too: it is walked once per instance.
      if (prototype.scope > 0 && !visited.empty()) {
        if (limit->remaining == 0) {
          limit->exceeded = true;
          return;
        }
        --limit->remaining;
      }
      if (current.node_id < 0 ||
          static_cast<size_t>(current.node_id) >= scene.nodes.size()) {
        continue;
      }
      if (!visited.insert(current.node_id).second) continue;
      const SceneNode& node =
          scene.nodes[static_cast<size_t>(current.node_id)];
      const Matrix4 relative = MulMatrix4(node.local_transform, current.parent);
      if (node.type == NodeType::PointInstancer) {
        // Only its instances draw; the prims below it are prototypes.
        QueueNestedInstances(scene, node, relative, prototype.scope, &scopes,
                             &pending, limit);
        continue;
      }
      if (node.type == NodeType::Mesh && node.data_id >= 0) {
        out_ids->push_back(node.data_id);
        out_transforms->push_back(relative);
      }

      // Push in reverse so the pop order matches the recursive ascending-child
      // order (prototype mesh/draw order is observable).
      for (auto it = node.children.rbegin(); it != node.children.rend(); ++it) {
        stack.push_back(PendingNode{*it, relative});
      }
    }
  }
}

void ResolvePointInstancerPrototypeBindingsImpl(RenderScene* scene,
                                                RenderPointInstancer* instancer,
                                                NestedInstanceLimit* limit) {
  if (!scene || !instancer) return;
  NestedInstanceLimit default_limit;
  if (!limit) limit = &default_limit;

  instancer->prototype_node_ids.clear();
  instancer->prototype_mesh_offsets.clear();
  instancer->prototype_mesh_ids.clear();
  instancer->prototype_mesh_transforms.clear();
  instancer->prototype_node_ids.reserve(instancer->prototype_paths.size());
  instancer->prototype_mesh_offsets.reserve(instancer->prototype_paths.size() + 1);
  instancer->prototype_mesh_offsets.push_back(0);

  for (const std::string& path : instancer->prototype_paths) {
    int32_t node_id = -1;
    const auto node_it = scene->node_by_path.find(path);
    if (node_it != scene->node_by_path.end()) {
      node_id = node_it->second;
    }
    instancer->prototype_node_ids.push_back(node_id);
    CollectMeshIdsUnderNode(*scene, node_id, instancer, limit,
                            &instancer->prototype_mesh_ids,
                            &instancer->prototype_mesh_transforms);
    instancer->prototype_mesh_offsets.push_back(
        static_cast<uint32_t>(instancer->prototype_mesh_ids.size()));
  }
}

bool AppendPointInstanceDrawsImpl(int32_t instancer_id,
                                  RenderPointInstancer* instancer,
                                  RenderScene* scene, size_t max_draws) {
  if (!scene || !instancer || instancer_id < 0) return true;
  instancer->draw_start = static_cast<uint32_t>(scene->point_instance_draws.size());
  instancer->draw_count = 0;
  if (!instancer->valid) return true;

  const size_t instance_count = instancer->instance_count();
  // Draw expansion consumes the source arrays. Compact-only instancers have
  // proto_indices empty but report a nonzero compact instance count; they must
  // not be indexed as if the source arrays were retained.
  if (instancer->proto_indices.size() < instance_count) return true;

  // Count visible runs, saturating at the remaining budget. Reserve once
  // so vector growth cannot round a partial final run past max_draws.
  auto& draws = scene->point_instance_draws;
  size_t target = draws.size();
  const auto& offsets = instancer->prototype_mesh_offsets;
  for (size_t i = 0; i < instance_count && target < max_draws; ++i) {
    if (i < instancer->instance_visible.size() && !instancer->instance_visible[i])
      continue;
    const int32_t proto = instancer->proto_indices[i];
    if (proto < 0 || size_t(proto) + 1 >= offsets.size()) continue;
    const size_t begin = offsets[size_t(proto)];
    const size_t end = std::min<size_t>(offsets[size_t(proto) + 1],
                                        instancer->prototype_mesh_ids.size());
    if (end > begin) target += std::min(end - begin, max_draws - target);
  }
  draws.reserve(target);

  for (size_t instance_index = 0; instance_index < instance_count; ++instance_index) {
    if (instance_index < instancer->instance_visible.size() &&
        !instancer->instance_visible[instance_index]) {
      continue;
    }
    const int32_t proto_index = instancer->proto_indices[instance_index];
    if (proto_index < 0 ||
        static_cast<size_t>(proto_index) + 1 >=
            instancer->prototype_mesh_offsets.size()) {
      continue;
    }

    const uint32_t begin =
        instancer->prototype_mesh_offsets[static_cast<size_t>(proto_index)];
    const uint32_t end =
        instancer->prototype_mesh_offsets[static_cast<size_t>(proto_index) + 1];
    for (uint32_t mesh_ref = begin; mesh_ref < end; ++mesh_ref) {
      if (mesh_ref >= instancer->prototype_mesh_ids.size()) break;
      const int32_t mesh_id = instancer->prototype_mesh_ids[mesh_ref];
      if (mesh_id < 0) continue;
      if (scene->point_instance_draws.size() >= max_draws) return false;

      RenderPointInstanceDraw draw;
      draw.point_instancer_id = instancer_id;
      draw.instance_index = static_cast<uint32_t>(instance_index);
      draw.prototype_index = static_cast<uint32_t>(proto_index);
      draw.mesh_id = mesh_id;
      if (static_cast<size_t>(mesh_id) < scene->meshes.size()) {
        draw.material_id = scene->meshes[static_cast<size_t>(mesh_id)].material_id;
      }
      Matrix4 instance_transform = Matrix4::Identity();
      if (instance_index < instancer->transforms.size()) {
        instance_transform = instancer->transforms[instance_index];
      }
      if (mesh_ref < instancer->prototype_mesh_transforms.size()) {
        draw.transform = MulMatrix4(instancer->prototype_mesh_transforms[mesh_ref],
                                    instance_transform);
      } else {
        draw.transform = instance_transform;
      }
      scene->point_instance_draws.push_back(draw);
      ++instancer->draw_count;
    }
  }
  return true;
}
}  // namespace
void ResolvePointInstancerPrototypeBindings(RenderScene* scene,
                                            RenderPointInstancer* instancer,
                                            NestedInstanceLimit* nested_limit) {
  ResolvePointInstancerPrototypeBindingsImpl(scene, instancer, nested_limit);
}
bool AppendPointInstanceDraws(int32_t instancer_id,
                              RenderPointInstancer* instancer,
                              RenderScene* scene, size_t max_draws) {
  return AppendPointInstanceDrawsImpl(instancer_id, instancer, scene,
                                      max_draws);
}
}}  // namespace lightusd::tydra
