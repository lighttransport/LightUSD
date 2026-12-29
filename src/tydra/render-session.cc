// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.

#include "render-session.hh"
#include "render-converter-failures.hh"

#include <algorithm>
#include <cmath>
#include <map>
#include <limits>
#include <mutex>
#include <new>
#include <set>
#include <utility>

#include "stage/stage.hh"
#include "render-converter.hh"
#include "render-converter-instance-meshes.hh"
#include "render-converter-material-finalize.hh"

namespace lightusd {
namespace tydra {
namespace {

using IdMap = std::unordered_map<std::string, RenderId>;
class RenderOperationScope;
thread_local const RenderOperationScope* active_render_operation = nullptr;

class RenderOperationScope {
 public:
  explicit RenderOperationScope(const void* session)
      : session_(session), previous_(active_render_operation) {
    active_render_operation = this;
  }
  ~RenderOperationScope() { active_render_operation = previous_; }

  bool Contains(const void* session) const {
    for (const RenderOperationScope* scope = this; scope;
         scope = scope->previous_) {
      if (scope->session_ == session) return true;
    }
    return false;
  }

 private:
  const void* session_;
  const RenderOperationScope* previous_;
};

bool RenderOperationActive(const void* session) {
  return active_render_operation && active_render_operation->Contains(session);
}

bool PathRelated(const std::string& key, const std::string& changed) {
  if (changed.empty() || changed == "/") return true;
  auto under = [](const std::string& value, const std::string& root) {
    return value == root ||
           (value.size() > root.size() &&
            value.compare(0, root.size(), root) == 0 &&
            // '.': clones made for a PointInstancer ("/M.pointInstance[/I,0,0]").
            (value[root.size()] == '/' || value[root.size()] == '.'));
  };
  return under(key, changed) || under(changed, key);
}

std::string KeyOrIndex(const std::string& key, size_t index,
                       const char* prefix) {
  if (!key.empty()) return key;
  return std::string(prefix) + std::to_string(index);
}

bool KindAffected(RenderResourceKind kind,
                  ::lightusd::StageChangeFlag flags) {
  using Flag = ::lightusd::StageChangeFlag;
  if (::lightusd::HasStageChange(flags, Flag::Resync)) return true;
  switch (kind) {
    case RenderResourceKind::Node:
      return ::lightusd::HasStageChange(flags, Flag::Transform) ||
             ::lightusd::HasStageChange(flags, Flag::Visibility) ||
             ::lightusd::HasStageChange(flags, Flag::Metadata);
    case RenderResourceKind::Mesh:
    case RenderResourceKind::Points:
    case RenderResourceKind::Curves:
      // Material bindings are authored on the gprim, an ancestor or a
      // GeomSubset.
      if (::lightusd::HasStageChange(flags, Flag::Material)) return true;
      [[fallthrough]];
    case RenderResourceKind::PointInstancer:
      return ::lightusd::HasStageChange(flags, Flag::Topology) ||
             ::lightusd::HasStageChange(flags, Flag::Primvar) ||
             ::lightusd::HasStageChange(flags, Flag::Transform) ||
             ::lightusd::HasStageChange(flags, Flag::Animation) ||
             ::lightusd::HasStageChange(flags, Flag::Visibility);
    case RenderResourceKind::Material:
      return ::lightusd::HasStageChange(flags, Flag::Material);
    case RenderResourceKind::Texture:
    case RenderResourceKind::Image:
      return ::lightusd::HasStageChange(flags, Flag::Texture) ||
             ::lightusd::HasStageChange(flags, Flag::Material);
    case RenderResourceKind::Light:
      return ::lightusd::HasStageChange(flags, Flag::Light) ||
             ::lightusd::HasStageChange(flags, Flag::Transform) ||
             ::lightusd::HasStageChange(flags, Flag::Animation);
    case RenderResourceKind::Camera:
      return ::lightusd::HasStageChange(flags, Flag::Camera) ||
             ::lightusd::HasStageChange(flags, Flag::Transform) ||
             ::lightusd::HasStageChange(flags, Flag::Animation);
    case RenderResourceKind::Animation:
    case RenderResourceKind::Skeleton:
      return ::lightusd::HasStageChange(flags, Flag::Animation) ||
             ::lightusd::HasStageChange(flags, Flag::Topology);
  }
  return true;
}

// Resources name each other by array index, and a full reconversion may
// renumber the arrays. True when `a` and `b` hold the same indices.
bool SameReferences(const SceneNode& a, const SceneNode& b) {
  return a.data_id == b.data_id && a.parent_id == b.parent_id &&
         a.children == b.children;
}
bool SameReferences(const RenderMesh& a, const RenderMesh& b) {
  if (a.material_id != b.material_id ||
      a.material_subsets.size() != b.material_subsets.size()) {
    return false;
  }
  for (size_t i = 0; i < a.material_subsets.size(); ++i) {
    if (a.material_subsets[i].material_id != b.material_subsets[i].material_id)
      return false;
  }
  return (a.skin ? a.skin->skeleton_id : -1) ==
         (b.skin ? b.skin->skeleton_id : -1);
}
bool SameReferences(const RenderPoints& a, const RenderPoints& b) {
  return a.material_id == b.material_id;
}
bool SameReferences(const RenderCurves& a, const RenderCurves& b) {
  return a.material_id == b.material_id;
}
bool SameReferences(const RenderPointInstancer& a,
                    const RenderPointInstancer& b) {
  return a.prototype_node_ids == b.prototype_node_ids &&
         a.prototype_mesh_ids == b.prototype_mesh_ids &&
         a.prototype_mesh_offsets == b.prototype_mesh_offsets &&
         std::equal(a.prototype_mesh_transforms.begin(),
                    a.prototype_mesh_transforms.end(),
                    b.prototype_mesh_transforms.begin(),
                    b.prototype_mesh_transforms.end(),
                    [](const Matrix4& x, const Matrix4& y) {
                      return std::equal(x.m, x.m + 16, y.m);
                    }) &&
         a.draw_start == b.draw_start && a.draw_count == b.draw_count;
}
bool SameReferences(const RenderTexture& a, const RenderTexture& b) {
  return a.image_id == b.image_id && a.udim_texture_id == b.udim_texture_id;
}
bool SameReferences(const RenderLight& a, const RenderLight& b) {
  if (a.type != b.type ||
      a.light_link_mesh_indices != b.light_link_mesh_indices ||
      a.shadow_link_mesh_indices != b.shadow_link_mesh_indices) {
    return false;
  }
  return a.type != LightType::Dome ||
         a.params.dome.texture_id == b.params.dome.texture_id;
}
bool SameReferences(const AnimationClip& a, const AnimationClip& b) {
  if (a.channels.size() != b.channels.size()) return false;
  for (size_t i = 0; i < a.channels.size(); ++i) {
    if (a.channels[i].target_node != b.channels[i].target_node ||
        a.channels[i].target_skeleton != b.channels[i].target_skeleton) {
      return false;
    }
  }
  return true;
}
bool SameReferences(const Skeleton& a, const Skeleton& b) {
  return a.animation_id == b.animation_id;
}
bool SameReferences(const TextureImage&, const TextureImage&) { return true; }
bool SameReferences(const RenderCamera&, const RenderCamera&) { return true; }
// Compared through the texture table instead; see ReferenceTracker.
bool SameReferences(const RenderMaterial&, const RenderMaterial&) {
  return true;
}

// Finds the resources whose indices differ from the previously sent scene.
template <typename T, typename KeyFn>
class ReferenceTracker {
 public:
  // `previous` may be null (nothing was sent yet). `renumbered` marks every
  // resource as changed.
  ReferenceTracker(const std::vector<T>* previous, bool renumbered,
                   KeyFn key_fn)
      : previous_(previous), renumbered_(renumbered), key_fn_(key_fn) {}

  bool Changed(const std::string& key, size_t index, const T& value) {
    if (renumbered_ || !previous_) return true;
    // Most resources keep their position, so the map is rarely built.
    if (index < previous_->size() &&
        key_fn_((*previous_)[index], index) == key) {
      return !SameReferences((*previous_)[index], value);
    }
    if (by_key_.empty()) {
      std::unordered_map<std::string, size_t> occurrences;
      by_key_.reserve(previous_->size());
      for (size_t i = 0; i < previous_->size(); ++i) {
        std::string old_key = key_fn_((*previous_)[i], i);
        const size_t occurrence = occurrences[old_key]++;
        if (occurrence != 0) old_key += "#" + std::to_string(occurrence);
        by_key_.emplace(std::move(old_key), i);
      }
    }
    const auto found = by_key_.find(key);
    return found == by_key_.end() ||
           !SameReferences((*previous_)[found->second], value);
  }

 private:
  const std::vector<T>* previous_;
  bool renumbered_;
  KeyFn key_fn_;
  std::unordered_map<std::string, size_t> by_key_;
};

template <typename T, typename KeyFn>
ReferenceTracker<T, KeyFn> TrackReferences(const std::vector<T>* previous,
                                           bool renumbered, KeyFn key_fn) {
  return ReferenceTracker<T, KeyFn>(previous, renumbered, key_fn);
}

// True when a texture index of `previous` means another texture in `next`.
// Materials hold too many texture slots to compare one by one, so all of them
// are sent again then.
bool TexturesRenumbered(const RenderScene* previous, const RenderScene& next) {
  if (!previous) return true;
  if (previous->textures.size() > next.textures.size()) return true;
  for (size_t i = 0; i < previous->textures.size(); ++i) {
    if (previous->textures[i].prim_path != next.textures[i].prim_path)
      return true;
  }
  return false;
}

}  // namespace

struct PreparedRenderUpdate::Impl {
  std::shared_ptr<const void> owner;
  uint64_t base_revision = 0;
  uint64_t new_revision = 0;
  ::lightusd::StageChangeSet changes;
  std::shared_ptr<RenderScene> scene;
  std::map<RenderResourceKind, IdMap> ids;
  RenderId next_id = 1;
  double time_code = 0.0;
  RenderUpdateResult result;
};

namespace {
class AcceptSceneUpdateSink final : public SceneUpdateSink {
 public:
  bool BeginUpdate(uint64_t, uint64_t, bool) override { return true; }
  bool EndUpdate() override { return true; }
};
}  // namespace

struct RenderSession::Impl {
  explicit Impl(const ConverterConfig& config)
      : converter(config), max_resident_bytes(config.limits.max_resident_bytes),
        transaction_owner(new int(0)), time_code(config.time_code) {}

  mutable std::recursive_mutex operation_mu;
  mutable std::mutex publication_mu;
  RenderSceneConverter converter;
  size_t max_resident_bytes;
  std::shared_ptr<int> transaction_owner;
  std::shared_ptr<RenderScene> scene;
  uint64_t revision = 0;
  RenderId next_id = 1;
  std::map<RenderResourceKind, IdMap> ids;
  /* Conversion time. `time_pending` marks a time change the committed scene
   * has not been converted at yet, which forces the next update to re-convert
   * everything instead of taking the no-op or mesh-patch shortcuts. */
  double time_code;
  bool time_pending = false;

  bool IsAffected(RenderResourceKind kind, const std::string& key,
                  const ::lightusd::StageChangeSet& changes) const {
    if (revision == 0 || changes.full_resync ||
        changes.base_revision != revision) {
      return true;
    }
    for (const auto& change : changes.prims) {
      if (KindAffected(kind, change.flags) &&
          PathRelated(key, change.path.str())) {
        return true;
      }
    }
    return changes.stage_metadata_changed && kind == RenderResourceKind::Node;
  }

  // Volumes and particle fields reach the sink through UpdateCatalog only and
  // have no RenderResourceKind; any edit to their inputs matters.
  bool TouchesVolumetrics(const ::lightusd::Stage& stage,
                          const std::string& changed) const {
    // By type first: a field that failed to resolve is not in the scene.
    const ::lightusd::UsdPrim prim = stage.GetPrimAtPath(changed);
    if (prim) {
      const std::string& type = prim.GetTypeName();
      if (type == "Volume" || type == "OpenVDBAsset" ||
          type == "Field3DAsset" || type.compare(0, 13, "ParticleField") == 0) {
        return true;
      }
    }
    if (!scene) return false;
    for (const RenderVolume& volume : scene->volumes) {
      if (PathRelated(volume.prim_path, changed) ||
          (!volume.material_path.empty() &&
           PathRelated(volume.material_path, changed))) {
        return true;
      }
      for (const RenderVolumeField& field : volume.fields) {
        const std::string& field_prim = field.field.request.field_prim;
        if (!field_prim.empty() && PathRelated(field_prim, changed)) return true;
      }
    }
    for (const RenderParticleField& particles : scene->particle_fields) {
      if (PathRelated(particles.prim_path, changed)) return true;
    }
    return false;
  }

  bool HasRenderEffect(const ::lightusd::Stage& stage,
                       const ::lightusd::StageChangeSet& changes) const {
    if (changes.full_resync) return true;
    if (changes.stage_metadata_changed) return true;
    for (const auto& change : changes.prims) {
      if (TouchesVolumetrics(stage, change.path.str())) return true;
      if (::lightusd::HasStageChange(
              change.flags, ::lightusd::StageChangeFlag::Resync)) {
        return true;
      }
      for (const auto& kind_map : ids) {
        for (const auto& resource : kind_map.second) {
          if (KindAffected(kind_map.first, change.flags) &&
              PathRelated(resource.first, change.path.str())) {
            return true;
          }
        }
      }
    }
    return false;
  }

  bool CanPatchMeshes(const ::lightusd::StageChangeSet& changes,
                      std::vector<size_t>* affected) const {
    using Flag = ::lightusd::StageChangeFlag;
    if (!scene || revision == 0 || changes.full_resync ||
        changes.stage_metadata_changed || changes.prims.empty() || !affected) {
      return false;
    }
    constexpr uint32_t allowed = static_cast<uint32_t>(Flag::Topology) |
                                 static_cast<uint32_t>(Flag::Primvar);
    std::set<size_t> unique;
    for (const auto& change : changes.prims) {
      const uint32_t flags = static_cast<uint32_t>(change.flags);
      if (flags == 0 || (flags & ~allowed) != 0) return false;
      // Skinning and morph bindings are resolved against the whole scene.
      for (const std::string& property : change.properties) {
        if (property.find("skel:") != std::string::npos) return false;
      }
      const std::string path = change.path.str();
      bool found = false;
      for (size_t i = 0; i < scene->meshes.size(); ++i) {
        if (scene->meshes[i].prim_path == path) {
          // GeomSubset ranges live in topology space and require the full
          // material-binding finalization pass after a topology edit. Skinned
          // and morphed meshes likewise require skeleton/channel finalization.
          if (!scene->meshes[i].material_subsets.empty() ||
              scene->meshes[i].has_skin() ||
              scene->meshes[i].has_blend_shapes()) {
            return false;
          }
          unique.insert(i);
          found = true;
          break;
        }
      }
      // A topology edit that adds/removes a renderable needs the full catalog
      // extraction path so hierarchy and resource maps are rebuilt together.
      if (!found) return false;
    }
    affected->assign(unique.begin(), unique.end());
    return !affected->empty();
  }

  RenderUpdateResult ApplyNoOp(
      const ::lightusd::StageSnapshot& snapshot, SceneUpdateSink* sink,
      bool publish, std::shared_ptr<RenderScene>* prepared_scene,
      std::map<RenderResourceKind, IdMap>* prepared_ids,
      RenderId* prepared_next_id) {
    RenderUpdateResult out;
    out.revision = revision;
    out.full_resync = false;
    if (!sink->BeginUpdate(revision, snapshot.revision, false) ||
        !scene || !sink->UpdateCatalog(*scene) || !sink->EndUpdate()) {
      out.error = "RenderSession: sink rejected no-op update";
      out.status = ::lightusd::OperationStatus::SinkRejected;
      sink->AbortUpdate();
      return out;
    }
    if (publish) {
      std::lock_guard<std::mutex> lock(publication_mu);
      revision = snapshot.revision;
      out.revision = revision;
    } else {
      if (prepared_scene) *prepared_scene = scene;
      if (prepared_ids) *prepared_ids = ids;
      if (prepared_next_id) *prepared_next_id = next_id;
      out.revision = snapshot.revision;
    }
    out.success = true;
    out.status = ::lightusd::OperationStatus::Ok;
    return out;
  }

  RenderId IdFor(RenderResourceKind kind, const std::string& key,
                 IdMap* next_keys, RenderId* candidate_next_id,
                 bool* candidate_exhausted) const {
    const auto kind_it = ids.find(kind);
    const IdMap* current = kind_it == ids.end() ? nullptr : &kind_it->second;
    const auto found = current ? current->find(key) : IdMap::const_iterator{};
    RenderId id = current && found != current->end() ? found->second
                                                     : kInvalidRenderId;
    if (!current || found == current->end()) {
      if (*candidate_next_id == (std::numeric_limits<RenderId>::max)()) {
        *candidate_exhausted = true;
        return kInvalidRenderId;
      }
      id = (*candidate_next_id)++;
    }
    (*next_keys)[key] = id;
    return id;
  }

  template <typename T, typename KeyFn, typename EmitFn>
  bool EmitVector(RenderResourceKind kind, const std::vector<T>& values,
                  const std::vector<T>* previous, bool renumbered,
                  const ::lightusd::StageChangeSet& changes,
                  KeyFn key_fn, EmitFn emit,
                  IdMap* next_keys, size_t* upserts,
                  RenderId* candidate_next_id,
                  bool* candidate_exhausted) {
    std::unordered_map<std::string, size_t> occurrences;
    auto references = TrackReferences(previous, renumbered, key_fn);
    for (size_t i = 0; i < values.size(); ++i) {
      std::string key = key_fn(values[i], i);
      const size_t occurrence = occurrences[key]++;
      if (occurrence != 0) {
        key += "#" + std::to_string(occurrence);
      }
      const RenderId id = IdFor(kind, key, next_keys, candidate_next_id,
                                candidate_exhausted);
      if (id == kInvalidRenderId) return false;
      if (IsAffected(kind, key, changes) ||
          references.Changed(key, i, values[i])) {
        if (!emit(id, values[i])) return false;
        ++*upserts;
      }
    }
    return true;
  }

  RenderUpdateResult Apply(const ::lightusd::StageSnapshot& snapshot,
                           const ::lightusd::StageChangeSet& requested,
                           SceneUpdateSink* sink, bool publish = true,
                           std::shared_ptr<RenderScene>* prepared_scene = nullptr,
                           std::map<RenderResourceKind, IdMap>* prepared_ids = nullptr,
                           RenderId* prepared_next_id = nullptr) {
    RenderUpdateResult out;
    out.revision = revision;
    if (!snapshot || !sink) {
      out.error = !snapshot ? "RenderSession: invalid stage snapshot"
                            : "RenderSession: null update sink";
      out.status = ::lightusd::OperationStatus::InvalidArgument;
      return out;
    }
    if (revision != 0 && snapshot.revision <= revision) {
      out.error = "RenderSession: snapshot revision is not newer";
      out.status = ::lightusd::OperationStatus::StaleRevision;
      return out;
    }

    ::lightusd::StageChangeSet changes = requested;
    if (revision == 0 || changes.base_revision != revision ||
        changes.new_revision != snapshot.revision) {
      changes.base_revision = revision;
      changes.new_revision = snapshot.revision;
      changes.full_resync = true;
    }
    converter.SetTimeCode(time_code);
    if (time_pending) changes.full_resync = true;
    out.full_resync = changes.full_resync;

    // A transaction may advance the immutable Stage revision without changing
    // any render-affecting data (for example an edit batch that resolves to the
    // already-authored value). Preserve the sink's revision protocol without
    // paying for a complete Stage -> RenderScene conversion.
    if (revision != 0 &&
        (changes.empty() || !HasRenderEffect(*snapshot.stage, changes))) {
      return ApplyNoOp(snapshot, sink, publish, prepared_scene, prepared_ids,
                       prepared_next_id);
    }

    std::vector<size_t> patched_meshes;
    bool mesh_patch = CanPatchMeshes(changes, &patched_meshes);
    std::shared_ptr<RenderScene> committed;
    if (mesh_patch) {
      committed.reset(new (std::nothrow) RenderScene(*scene));
      if (committed) {
        OperationFailures failures;
        OperationFailures::Scope failure_scope(failures);
        converter.BeginOperation();
        for (size_t index : patched_meshes) {
          const std::string path = committed->meshes[index].prim_path;
          const ::lightusd::UsdPrim prim =
              snapshot.stage->GetPrimAtPath(path);
          RenderMesh replacement;
          const bool converted = converter.ConvertRenderableMesh(
              *snapshot.stage, prim, &replacement);
          if (!converted) {
            out.error = converter.GetLastError();
            out.status = converter.GetLastIndividualStatus();
            if (out.status == OperationStatus::Unsupported)
              out.status = OperationStatus::InvalidData;
            return out;
          }
          // Geometry-only changes retain the already resolved material table.
          replacement.material_id = committed->meshes[index].material_id;
          replacement.material_subsets =
              committed->meshes[index].material_subsets;
          out.converted_scene_bytes += replacement.memory_usage();
          committed->meshes[index] = std::move(replacement);
        }
        // Material UV selection is finalized after geometry extraction in the
        // full path; a primvar update can newly satisfy a texture's UV set.
        std::vector<std::string> promotion_warnings;
        PromoteMaterialUVPrimvars(committed.get(), &promotion_warnings);
        out.warnings.insert(out.warnings.end(), promotion_warnings.begin(),
                            promotion_warnings.end());
        std::vector<std::string> refreshed_clones;
        if (!RefreshPointInstanceExpandedMeshes(committed.get(), patched_meshes,
                                                &refreshed_clones)) {
          out.warnings.push_back(
              "RenderSession: could not refresh a point-instancer clone");
        }
        if (ConversionFailed(failures, out.status, out.error)) return out;
        for (const std::string& path : refreshed_clones) {
          ::lightusd::PrimChange clone_change;
          clone_change.path = ::lightusd::Path(path);
          clone_change.flags = ::lightusd::StageChangeFlag::Topology;
          changes.prims.push_back(std::move(clone_change));
        }
        out.converted_resource_count =
            patched_meshes.size() + refreshed_clones.size();
      }
    } else {
      ConvertResult converted = converter.Convert(*snapshot.stage);
      out.warnings = converted.warnings;
      if (!converted.success) {
        out.error = converted.error;
        out.status = converted.status;
        return out;
      }
      committed.reset(
          new (std::nothrow) RenderScene(std::move(converted.scene)));
    }
    if (!committed) {
      out.error = "RenderSession: unable to prepare render scene";
      out.status = ::lightusd::OperationStatus::AllocationFailure;
      return out;
    }
    RenderScene& next = *committed;
    const size_t retained_bytes = next.memory_usage();
    if (retained_bytes > max_resident_bytes) {
      out.error = "RenderSession: candidate scene exceeds resident memory limit";
      out.status = ::lightusd::OperationStatus::ResourceLimit;
      return out;
    }
    if (!mesh_patch) {
      out.converted_resource_count =
          next.images.size() + next.textures.size() + next.materials.size() +
          next.meshes.size() + next.points.size() + next.curves.size() +
          next.point_instancers.size() + next.skeletons.size() +
          next.animations.size() + next.lights.size() + next.cameras.size() +
          next.nodes.size();
      out.converted_scene_bytes = retained_bytes;
    }
    if (!sink->BeginUpdate(revision, snapshot.revision, changes.full_resync) ||
        !sink->UpdateCatalog(next)) {
      out.error = "RenderSession: sink rejected update start/catalog";
      out.status = ::lightusd::OperationStatus::SinkRejected;
      sink->AbortUpdate();
      return out;
    }

    std::map<RenderResourceKind, IdMap> next_ids;
    RenderId candidate_next_id = next_id;
    bool candidate_exhausted = false;
    bool ok = true;
    const RenderScene* previous = scene.get();
    const bool textures_renumbered = TexturesRenumbered(previous, next);
#define EMIT_VECTOR(KIND, MEMBER, KEY, METHOD)                                  \
    ok = ok && EmitVector(RenderResourceKind::KIND, next.MEMBER,                \
      previous ? &previous->MEMBER : nullptr,                                   \
      RenderResourceKind::KIND == RenderResourceKind::Material &&               \
          textures_renumbered,                                                  \
      changes,                                                                  \
      [](const auto& value, size_t index) {                                     \
        return KeyOrIndex(value.KEY, index, #KIND ":");                        \
      },                                                                        \
      [&](RenderId id, const auto& value) { return sink->METHOD(id, value); },   \
      &next_ids[RenderResourceKind::KIND], &out.upsert_count,                   \
      &candidate_next_id, &candidate_exhausted)

    EMIT_VECTOR(Image, images, resolved_path, UpsertImage);
    EMIT_VECTOR(Texture, textures, prim_path, UpsertTexture);
    EMIT_VECTOR(Material, materials, prim_path, UpsertMaterial);
    EMIT_VECTOR(Mesh, meshes, prim_path, UpsertMesh);
    EMIT_VECTOR(Points, points, prim_path, UpsertPoints);
    EMIT_VECTOR(Curves, curves, prim_path, UpsertCurves);
    EMIT_VECTOR(PointInstancer, point_instancers, prim_path,
                UpsertPointInstancer);
    EMIT_VECTOR(Skeleton, skeletons, prim_path, UpsertSkeleton);
    EMIT_VECTOR(Animation, animations, prim_path, UpsertAnimation);
    EMIT_VECTOR(Light, lights, prim_path, UpsertLight);
    EMIT_VECTOR(Camera, cameras, prim_path, UpsertCamera);
    EMIT_VECTOR(Node, nodes, prim_path, UpsertNode);
#undef EMIT_VECTOR

    if (ok) {
      for (const auto& kind_map : ids) {
        const IdMap& retained = next_ids[kind_map.first];
        for (const auto& old : kind_map.second) {
          if (retained.count(old.first) != 0) continue;
          RemovedRenderResource removed;
          removed.kind = kind_map.first;
          removed.id = old.second;
          removed.key = old.first;
          if (!sink->Remove(removed)) {
            ok = false;
            break;
          }
          ++out.remove_count;
        }
        if (!ok) break;
      }
    }
    if (!ok || !sink->EndUpdate()) {
      out.error = candidate_exhausted
          ? "RenderSession: stable resource ID space exhausted"
          : "RenderSession: sink rejected resource update";
      out.status = candidate_exhausted
          ? ::lightusd::OperationStatus::ResourceLimit
          : ::lightusd::OperationStatus::SinkRejected;
      sink->AbortUpdate();
      return out;
    }

    if (publish) {
      std::lock_guard<std::mutex> lock(publication_mu);
      scene = std::move(committed);
      ids = std::move(next_ids);
      next_id = candidate_next_id;
      revision = snapshot.revision;
      time_pending = false;
      out.revision = revision;
    } else {
      if (prepared_scene) *prepared_scene = std::move(committed);
      if (prepared_ids) *prepared_ids = std::move(next_ids);
      if (prepared_next_id) *prepared_next_id = candidate_next_id;
      out.revision = snapshot.revision;
    }
    out.success = true;
    out.status = ::lightusd::OperationStatus::Ok;
    return out;
  }
};

PreparedRenderUpdate::PreparedRenderUpdate() = default;
PreparedRenderUpdate::~PreparedRenderUpdate() = default;
PreparedRenderUpdate::PreparedRenderUpdate(PreparedRenderUpdate&&) noexcept =
    default;
PreparedRenderUpdate& PreparedRenderUpdate::operator=(
    PreparedRenderUpdate&&) noexcept = default;
PreparedRenderUpdate::operator bool() const {
  return impl_ && impl_->scene;
}
uint64_t PreparedRenderUpdate::base_revision() const {
  return impl_ ? impl_->base_revision : 0;
}
uint64_t PreparedRenderUpdate::new_revision() const {
  return impl_ ? impl_->new_revision : 0;
}
const RenderScene* PreparedRenderUpdate::scene() const {
  return impl_ ? impl_->scene.get() : nullptr;
}
std::shared_ptr<const RenderScene> PreparedRenderUpdate::scene_owner() const {
  return impl_ ? impl_->scene : nullptr;
}
const std::vector<std::string>* PreparedRenderUpdate::warnings() const {
  return impl_ ? &impl_->result.warnings : nullptr;
}

RenderSession::RenderSession() : RenderSession(ConverterConfig{}) {}
RenderSession::RenderSession(const ConverterConfig& config)
    : impl_(new Impl(config)) {}
RenderSession::~RenderSession() = default;
RenderSession::RenderSession(RenderSession&&) noexcept = default;
RenderSession& RenderSession::operator=(RenderSession&&) noexcept = default;

RenderUpdateResult RenderSession::Initialize(
    const ::lightusd::StageSnapshot& snapshot, SceneUpdateSink* sink) {
  PreparedRenderUpdate prepared;
  RenderUpdateResult result = PrepareInitialize(snapshot, &prepared);
  return result ? Commit(std::move(prepared), sink) : result;
}

RenderUpdateResult RenderSession::Apply(
    const ::lightusd::StageSnapshot& snapshot,
    const ::lightusd::StageChangeSet& changes, SceneUpdateSink* sink) {
  PreparedRenderUpdate prepared;
  RenderUpdateResult result = Prepare(snapshot, changes, &prepared);
  return result ? Commit(std::move(prepared), sink) : result;
}

RenderUpdateResult RenderSession::PrepareInitialize(
    const ::lightusd::StageSnapshot& snapshot,
    PreparedRenderUpdate* prepared) {
  ::lightusd::StageChangeSet full;
  full.new_revision = snapshot.revision;
  full.full_resync = true;
  return Prepare(snapshot, full, prepared);
}

RenderUpdateResult RenderSession::Prepare(
    const ::lightusd::StageSnapshot& snapshot,
    const ::lightusd::StageChangeSet& requested,
    PreparedRenderUpdate* prepared) {
  if (!prepared) {
    RenderUpdateResult result;
    result.status = ::lightusd::OperationStatus::InvalidArgument;
    result.error = "RenderSession: null prepared-update destination";
    result.revision = revision();
    return result;
  }
  prepared->impl_.reset();
  if (RenderOperationActive(impl_.get())) {
    RenderUpdateResult result;
    result.status = ::lightusd::OperationStatus::Busy;
    result.error = "render session update is already in progress";
    result.revision = GetSnapshot().revision;
    return result;
  }
  std::lock_guard<std::recursive_mutex> lock(impl_->operation_mu);
  RenderOperationScope operation_scope(impl_.get());
  ::lightusd::StageChangeSet changes = requested;
  if (impl_->revision == 0 || changes.base_revision != impl_->revision ||
      changes.new_revision != snapshot.revision) {
    changes.base_revision = impl_->revision;
    changes.new_revision = snapshot.revision;
    changes.full_resync = true;
  }
  std::unique_ptr<PreparedRenderUpdate::Impl> candidate(
      new (std::nothrow) PreparedRenderUpdate::Impl());
  if (!candidate) {
    RenderUpdateResult result;
    result.status = ::lightusd::OperationStatus::AllocationFailure;
    result.error = "RenderSession: unable to allocate prepared update";
    result.revision = impl_->revision;
    return result;
  }
  AcceptSceneUpdateSink accept;
  RenderUpdateResult result = impl_->Apply(
      snapshot, changes, &accept, false, &candidate->scene, &candidate->ids,
      &candidate->next_id);
  if (!result) return result;
  candidate->owner = impl_->transaction_owner;
  candidate->time_code = impl_->time_code;
  candidate->base_revision = changes.base_revision;
  candidate->new_revision = snapshot.revision;
  /* Apply() upgrades a pending time change to a full resync internally; the
   * candidate must describe the same update so Commit re-emits everything. */
  if (result.full_resync) changes.full_resync = true;
  candidate->changes = std::move(changes);
  candidate->result = result;
  prepared->impl_ = std::move(candidate);
  return result;
}

RenderUpdateResult RenderSession::Commit(PreparedRenderUpdate&& prepared,
                                         SceneUpdateSink* sink) {
  RenderUpdateResult invalid;
  invalid.status = ::lightusd::OperationStatus::InvalidArgument;
  invalid.revision = revision();
  if (!prepared.impl_ || !sink ||
      prepared.impl_->owner.get() != impl_->transaction_owner.get()) {
    invalid.error = !sink ? "RenderSession: null update sink"
                          : "RenderSession: invalid prepared update";
    return invalid;
  }
  if (RenderOperationActive(impl_.get())) {
    invalid.status = ::lightusd::OperationStatus::Busy;
    invalid.error = "render session update is already in progress";
    return invalid;
  }
  std::lock_guard<std::recursive_mutex> lock(impl_->operation_mu);
  RenderOperationScope operation_scope(impl_.get());
  PreparedRenderUpdate::Impl& candidate = *prepared.impl_;
  RenderUpdateResult out = candidate.result;
  if (candidate.base_revision != impl_->revision ||
      candidate.new_revision <= impl_->revision) {
    out.success = false;
    out.status = ::lightusd::OperationStatus::StaleRevision;
    out.error = "RenderSession: prepared update base revision is stale";
    out.revision = impl_->revision;
    return out;
  }
  if (!sink->BeginUpdate(candidate.base_revision, candidate.new_revision,
                         candidate.changes.full_resync) ||
      !sink->UpdateCatalog(*candidate.scene)) {
    out.success = false;
    out.status = ::lightusd::OperationStatus::SinkRejected;
    out.error = "RenderSession: sink rejected prepared update start/catalog";
    out.revision = impl_->revision;
    sink->AbortUpdate();
    return out;
  }

  size_t upserts = 0;
  bool ok = true;
  const RenderScene* previous = impl_->scene.get();
  const bool textures_renumbered =
      TexturesRenumbered(previous, *candidate.scene);
  auto emit_vector = [&](RenderResourceKind kind, const auto& values,
                         const auto* previous_values, auto key_fn, auto emit) {
    std::unordered_map<std::string, size_t> occurrences;
    auto references = TrackReferences(
        previous_values,
        kind == RenderResourceKind::Material && textures_renumbered, key_fn);
    const auto ids_it = candidate.ids.find(kind);
    if (ids_it == candidate.ids.end() && !values.empty()) return false;
    for (size_t i = 0; i < values.size(); ++i) {
      std::string key = key_fn(values[i], i);
      const size_t occurrence = occurrences[key]++;
      if (occurrence != 0) key += "#" + std::to_string(occurrence);
      const auto found = ids_it->second.find(key);
      if (found == ids_it->second.end()) return false;
      if (impl_->IsAffected(kind, key, candidate.changes) ||
          references.Changed(key, i, values[i])) {
        if (!emit(found->second, values[i])) return false;
        ++upserts;
      }
    }
    return true;
  };
#define EMIT_PREPARED(KIND, MEMBER, KEY, METHOD)                              \
  ok = ok && emit_vector(RenderResourceKind::KIND, candidate.scene->MEMBER,   \
    previous ? &previous->MEMBER : nullptr,                                    \
    [](const auto& value, size_t index) {                                     \
      return KeyOrIndex(value.KEY, index, #KIND ":");                       \
    },                                                                         \
    [&](RenderId id, const auto& value) { return sink->METHOD(id, value); })
  EMIT_PREPARED(Image, images, resolved_path, UpsertImage);
  EMIT_PREPARED(Texture, textures, prim_path, UpsertTexture);
  EMIT_PREPARED(Material, materials, prim_path, UpsertMaterial);
  EMIT_PREPARED(Mesh, meshes, prim_path, UpsertMesh);
  EMIT_PREPARED(Points, points, prim_path, UpsertPoints);
  EMIT_PREPARED(Curves, curves, prim_path, UpsertCurves);
  EMIT_PREPARED(PointInstancer, point_instancers, prim_path,
                UpsertPointInstancer);
  EMIT_PREPARED(Skeleton, skeletons, prim_path, UpsertSkeleton);
  EMIT_PREPARED(Animation, animations, prim_path, UpsertAnimation);
  EMIT_PREPARED(Light, lights, prim_path, UpsertLight);
  EMIT_PREPARED(Camera, cameras, prim_path, UpsertCamera);
  EMIT_PREPARED(Node, nodes, prim_path, UpsertNode);
#undef EMIT_PREPARED

  size_t removes = 0;
  if (ok) {
    for (const auto& kind_map : impl_->ids) {
      const auto retained_it = candidate.ids.find(kind_map.first);
      const IdMap empty;
      const IdMap& retained = retained_it == candidate.ids.end()
                                  ? empty
                                  : retained_it->second;
      for (const auto& old : kind_map.second) {
        if (retained.count(old.first) != 0) continue;
        if (!sink->Remove({kind_map.first, old.second, old.first})) {
          ok = false;
          break;
        }
        ++removes;
      }
      if (!ok) break;
    }
  }
  if (!ok || !sink->EndUpdate()) {
    out.success = false;
    out.status = ::lightusd::OperationStatus::SinkRejected;
    out.error = "RenderSession: sink rejected prepared resource update";
    out.revision = impl_->revision;
    sink->AbortUpdate();
    return out;
  }
  {
    std::lock_guard<std::mutex> publish_lock(impl_->publication_mu);
    impl_->scene = std::move(candidate.scene);
    impl_->ids = std::move(candidate.ids);
    impl_->next_id = candidate.next_id;
    impl_->revision = candidate.new_revision;
    /* A time change requested after Prepare leaves the pending flag set for
     * the next update instead of being swallowed here. */
    if (impl_->time_code == candidate.time_code) impl_->time_pending = false;
  }
  out.success = true;
  out.status = ::lightusd::OperationStatus::Ok;
  out.revision = candidate.new_revision;
  out.upsert_count = upserts;
  out.remove_count = removes;
  prepared.impl_.reset();
  return out;
}

void RenderSession::Abort(PreparedRenderUpdate* prepared) {
  if (prepared) prepared->impl_.reset();
}

void RenderSession::SetTimeCode(double time_code) {
  if (!std::isfinite(time_code)) return;
  std::lock_guard<std::recursive_mutex> lock(impl_->operation_mu);
  if (time_code == impl_->time_code) return;
  impl_->time_code = time_code;
  impl_->time_pending = true;
}

double RenderSession::GetTimeCode() const {
  std::lock_guard<std::recursive_mutex> lock(impl_->operation_mu);
  return impl_->time_code;
}

RenderSceneSnapshot RenderSession::GetSnapshot() const {
  RenderSceneSnapshot snapshot;
  std::lock_guard<std::mutex> lock(impl_->publication_mu);
  snapshot.revision = impl_->revision;
  snapshot.scene = impl_->scene;
  return snapshot;
}
uint64_t RenderSession::revision() const { return GetSnapshot().revision; }
RenderId RenderSession::ResourceId(RenderResourceKind kind,
                                   const std::string& key) const {
  std::lock_guard<std::recursive_mutex> lock(impl_->operation_mu);
  const auto kind_it = impl_->ids.find(kind);
  if (kind_it == impl_->ids.end()) return kInvalidRenderId;
  const auto resource_it = kind_it->second.find(key);
  return resource_it == kind_it->second.end() ? kInvalidRenderId
                                              : resource_it->second;
}
void RenderSession::Reset() {
  if (RenderOperationActive(impl_.get())) return;
  std::lock_guard<std::recursive_mutex> operation_lock(impl_->operation_mu);
  RenderOperationScope operation_scope(impl_.get());
  std::lock_guard<std::mutex> publish_lock(impl_->publication_mu);
  impl_->scene.reset();
  impl_->revision = 0;
  impl_->next_id = 1;
  impl_->ids.clear();
  impl_->time_pending = false;
}

}  // namespace tydra
}  // namespace lightusd
