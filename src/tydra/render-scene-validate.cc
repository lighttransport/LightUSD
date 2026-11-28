// SPDX-License-Identifier: Apache-2.0
#include "render-scene-validate.hh"
#include "render-mesh-validate.hh"

#include <algorithm>
#include <unordered_set>
#include <cmath>

namespace lightusd { namespace tydra {
namespace {

void Add(RenderSceneValidation* out, SceneIssueCode code, const std::string& path,
         const std::string& message) {
  out->ok = false;
  out->issues.push_back(SceneIssue{code, path, message});
}

bool DataCountForType(NodeType type, const RenderScene& s, size_t* count) {
  switch (type) {
    case NodeType::Xform: *count = 0; return true;
    case NodeType::Mesh: *count = s.meshes.size(); return true;
    case NodeType::Points: *count = s.points.size(); return true;
    case NodeType::PointInstancer: *count = s.point_instancers.size(); return true;
    case NodeType::Camera: *count = s.cameras.size(); return true;
    case NodeType::PointLight:
    case NodeType::DirectionalLight:
    case NodeType::SpotLight:
    case NodeType::RectLight:
    case NodeType::DiskLight:
    case NodeType::DomeLight:
    case NodeType::SphereLight: *count = s.lights.size(); return true;
    case NodeType::Skeleton: *count = s.skeletons.size(); return true;
    case NodeType::Curves: *count = s.curves.size(); return true;
  }
  *count = 0;
  return false;
}

}  // namespace

bool IndexInRange(size_t index, size_t count) noexcept { return index < count; }

RenderSceneValidation ValidateRenderScene(const RenderScene& scene) {
  RenderSceneValidation out;
  auto check_data = [&](const SceneNode& n) {
    size_t count = 0;
    if (!DataCountForType(n.type, scene, &count)) {
      Add(&out, SceneIssueCode::NodeTypeDataMismatch, n.prim_path,
          "unknown node type");
      return;
    }
    if (n.type == NodeType::Xform) {
      // Xform carriers can reference particle fields/volumes through data_id.
      return;
    }
    if (n.data_id < 0 || !IndexInRange(static_cast<size_t>(n.data_id), count))
      Add(&out, SceneIssueCode::NodeDataOutOfRange, n.prim_path,
          "node data id out of range");
  };

  std::unordered_set<int32_t> roots;
  for (int32_t r : scene.root_nodes) {
    if (r < 0 || !IndexInRange(static_cast<size_t>(r), scene.nodes.size()))
      Add(&out, SceneIssueCode::RootNodeOutOfRange, "", "root node out of range");
    else if (!roots.insert(r).second)
      Add(&out, SceneIssueCode::DuplicateRootNode, scene.nodes[r].prim_path,
          "duplicate root node");
  }

  for (size_t i = 0; i < scene.nodes.size(); ++i) {
    const SceneNode& n = scene.nodes[i];
    check_data(n);
    if (n.parent_id < -1 ||
        (n.parent_id >= 0 &&
         !IndexInRange(static_cast<size_t>(n.parent_id), scene.nodes.size())))
      Add(&out, SceneIssueCode::NodeParentOutOfRange, n.prim_path,
          "parent id out of range");
    else if (n.parent_id >= 0) {
      const SceneNode& p = scene.nodes[static_cast<size_t>(n.parent_id)];
      if (std::find(p.children.begin(), p.children.end(),
                    static_cast<int32_t>(i)) == p.children.end())
        Add(&out, SceneIssueCode::NodeParentChildMismatch, n.prim_path,
            "parent does not list this node as a child");
    }
    for (int32_t c : n.children) {
      if (c < 0 || !IndexInRange(static_cast<size_t>(c), scene.nodes.size())) {
        Add(&out, SceneIssueCode::NodeChildOutOfRange, n.prim_path,
            "child id out of range");
        continue;
      }
      if (scene.nodes[static_cast<size_t>(c)].parent_id != static_cast<int32_t>(i))
        Add(&out, SceneIssueCode::NodeParentChildMismatch, n.prim_path,
            "child parent_id does not point back");
    }
    if (n.is_instance && n.prototype_path.empty())
      Add(&out, SceneIssueCode::NodeInstancePrototypeMissing, n.prim_path,
          "instance node has no prototype path");
  }

  auto check_path_map = [&](const std::unordered_map<std::string, int32_t>& m,
                            size_t size, SceneIssueCode code) {
    for (const auto& kv : m) {
      if (kv.second < 0 || !IndexInRange(static_cast<size_t>(kv.second), size))
        Add(&out, code, kv.first, "path map index out of range");
    }
  };
  check_path_map(scene.node_by_path, scene.nodes.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.mesh_by_path, scene.meshes.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.points_by_path, scene.points.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.curves_by_path, scene.curves.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.point_instancer_by_path, scene.point_instancers.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.material_by_path, scene.materials.size(),
                 SceneIssueCode::PathMapOutOfRange);
  check_path_map(scene.volume_by_path, scene.volumes.size(),
                 SceneIssueCode::PathMapOutOfRange);
  for (const auto& kv : scene.mesh_by_path)
    if (IndexInRange(static_cast<size_t>(kv.second), scene.meshes.size()) &&
        scene.meshes[static_cast<size_t>(kv.second)].prim_path != kv.first)
      Add(&out, SceneIssueCode::PathMapPathMismatch, kv.first,
          "mesh path map key does not match mesh prim_path");

  auto check_material = [&](int32_t id, const std::string& path) {
    if (id < -1 || !IndexInRange(static_cast<size_t>(id), scene.materials.size()))
      if (id != -1)
        Add(&out, SceneIssueCode::MaterialOutOfRange, path,
            "material id out of range");
  };
  for (const RenderMesh& m : scene.meshes) {
    const RenderMeshValidation mv = ValidateRenderMesh(m);
    for (const auto& issue : mv.issues)
      Add(&out, SceneIssueCode::MeshInvariant, m.prim_path,
          "mesh invariant: " + issue.message);
    check_material(m.material_id, m.prim_path);
    for (const auto& s : m.material_subsets)
      check_material(s.material_id, m.prim_path);
    if (m.skin) {
      if (m.skin->skeleton_id != -1 &&
          !IndexInRange(static_cast<size_t>(m.skin->skeleton_id),
                        scene.skeletons.size()))
        Add(&out, SceneIssueCode::SkinSkeletonOutOfRange, m.prim_path,
            "skin skeleton id out of range");
      const size_t np = m.point_count();
      const size_t inf = m.skin->influences_per_vertex;
      if (m.skin->joint_indices.size() != m.skin->joint_weights.size() ||
          np * inf != m.skin->joint_weights.size())
        Add(&out, SceneIssueCode::SkinSizeMismatch, m.prim_path,
            "skin influence sizes mismatch");
    }
    for (const auto& b : m.blend_shapes) {
      const size_t elems = b.point_indices.empty() ? m.point_count()
                                                    : b.point_indices.size();
      if (b.point_offsets.size() % 3 != 0 ||
          b.point_offsets.size() / 3 != elems ||
          (!b.normal_offsets.empty() &&
           (b.normal_offsets.size() % 3 != 0 ||
            b.normal_offsets.size() / 3 != elems)))
        Add(&out, SceneIssueCode::BlendShapeSizeMismatch, m.prim_path,
            "blend shape offset size mismatch");
      for (uint32_t idx : b.point_indices)
        if (!IndexInRange(idx, m.point_count()))
          Add(&out, SceneIssueCode::BlendShapeSparseIndexOutOfRange,
              m.prim_path, "blend shape sparse index out of range");
      for (const auto& ib : b.inbetweens)
        if (ib.point_offsets.size() != b.point_offsets.size())
          Add(&out, SceneIssueCode::BlendShapeSizeMismatch, m.prim_path,
              "inbetween size mismatch");
    }
  }
  for (const RenderPoints& p : scene.points) check_material(p.material_id, p.prim_path);
  for (const RenderCurves& c : scene.curves) check_material(c.material_id, c.prim_path);

  for (const RenderPointInstancer& p : scene.point_instancers) {
    const size_t count = p.instance_count();
    if ((!p.positions.empty() && p.positions.size() % 3 != 0) ||
        (!p.orientations.empty() && p.orientations.size() % 4 != 0) ||
        (!p.scales.empty() && p.scales.size() % 3 != 0) ||
        (!p.transforms.empty() && p.transforms.size() != count) ||
        (!p.instance_visible.empty() && p.instance_visible.size() != count))
      Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
          "point instancer array sizes mismatch");
    for (int32_t pi : p.proto_indices)
      if (pi < 0 || !IndexInRange(static_cast<size_t>(pi), p.prototype_paths.size()))
        Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
            "proto index out of range");
    if (!p.prototype_mesh_offsets.empty()) {
      if (p.prototype_mesh_offsets.back() != p.prototype_mesh_ids.size())
        Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
            "prototype mesh CSR offset mismatch");
      for (size_t i = 1; i < p.prototype_mesh_offsets.size(); ++i)
        if (p.prototype_mesh_offsets[i] < p.prototype_mesh_offsets[i - 1])
          Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
              "prototype mesh CSR offsets not monotonic");
    }
    for (int32_t mid : p.prototype_mesh_ids)
      if (!IndexInRange(static_cast<size_t>(mid), scene.meshes.size()))
        Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
            "prototype mesh id out of range");
    for (int32_t nid : p.prototype_node_ids)
      if (!IndexInRange(static_cast<size_t>(nid), scene.nodes.size()))
        Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
            "prototype node id out of range");
    if (!p.has_valid_draw_range(scene.point_instance_draws.size()))
      Add(&out, SceneIssueCode::PointInstancerOutOfRange, p.prim_path,
          "draw range out of range");
  }
  for (const RenderPointInstanceDraw& d : scene.point_instance_draws) {
    if (!IndexInRange(static_cast<size_t>(d.point_instancer_id),
                      scene.point_instancers.size()) ||
        !IndexInRange(static_cast<size_t>(d.mesh_id), scene.meshes.size()) ||
        (d.expanded_mesh_id != -1 &&
         !IndexInRange(static_cast<size_t>(d.expanded_mesh_id),
                       scene.meshes.size())))
      Add(&out, SceneIssueCode::PointInstanceDrawOutOfRange, "", "draw index out of range");
    check_material(d.material_id, "");
  }

  for (const RenderTexture& t : scene.textures) {
    if (t.image_id != -1 &&
        !IndexInRange(static_cast<size_t>(t.image_id), scene.images.size()))
      Add(&out, SceneIssueCode::TextureImageOutOfRange, t.prim_path,
          "texture image id out of range");
  }
  for (const RenderUDIMTexture& u : scene.udim_textures)
    for (const auto& tile : u.tiles)
      if (tile.image_id != -1 &&
          !IndexInRange(static_cast<size_t>(tile.image_id), scene.images.size()))
        Add(&out, SceneIssueCode::UdimTileOutOfRange, u.prim_name,
            "UDIM tile image id out of range");

  for (const AnimationClip& a : scene.animations)
    for (const AnimationChannel& c : a.channels) {
      if (c.target_node != -1 &&
          !IndexInRange(static_cast<size_t>(c.target_node), scene.nodes.size()))
        Add(&out, SceneIssueCode::AnimationTargetOutOfRange, a.prim_path,
            "animation target node out of range");
      if (c.target_skeleton != -1 &&
          !IndexInRange(static_cast<size_t>(c.target_skeleton),
                        scene.skeletons.size()))
        Add(&out, SceneIssueCode::AnimationTargetOutOfRange, a.prim_path,
            "animation target skeleton out of range");
    }

  for (const Skeleton& s : scene.skeletons) {
    for (size_t j = 0; j < s.joints.size(); ++j) {
      const auto& joint = s.joints[j];
      if (joint.parent_id < -1 ||
          (joint.parent_id >= 0 &&
           !IndexInRange(static_cast<size_t>(joint.parent_id), s.joints.size())))
        Add(&out, SceneIssueCode::SkeletonJointOutOfRange, s.prim_path,
            "joint parent out of range");
      for (int32_t c : joint.children)
        if (!IndexInRange(static_cast<size_t>(c), s.joints.size()))
          Add(&out, SceneIssueCode::SkeletonJointOutOfRange, s.prim_path,
              "joint child out of range");
    }
  }
  for (const RenderVolume& v : scene.volumes)
    if (v.material_id != -1 &&
        !IndexInRange(static_cast<size_t>(v.material_id), scene.materials.size()))
      Add(&out, SceneIssueCode::VolumeMaterialOutOfRange, v.prim_path,
          "volume material id out of range");

  auto finite3 = [](const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
  };
  for (const RenderParticleField& p : scene.particle_fields) {
    const bool arrays_ok =
        p.positions.size() == p.count * 3 &&
        (p.orientations.empty() || p.orientations.size() == p.count * 4) &&
        (p.scales.empty() || p.scales.size() == p.count * 3) &&
        (p.opacities.empty() || p.opacities.size() == p.count) &&
        (p.sh_coefficients.empty() ||
         p.sh_coefficients.size() % (p.count ? p.count : 1) == 0);
    if (!arrays_ok)
      Add(&out, SceneIssueCode::ParticleFieldArraySize, p.prim_path,
          "particle field array size mismatch");
  }
  for (const RenderLight& l : scene.lights) {
    if (!std::isfinite(l.intensity) || !finite3(&l.color.x) ||
        !std::isfinite(l.exposure))
      Add(&out, SceneIssueCode::LightInvalid, l.prim_path,
          "non-finite light parameter");
  }
  for (const RenderCamera& c : scene.cameras) {
    if (!std::isfinite(c.near_clip) || !std::isfinite(c.far_clip) ||
        c.near_clip < 0.0f || c.far_clip <= c.near_clip ||
        (c.type == CameraType::Perspective &&
         (!std::isfinite(c.focal_length) || c.focal_length <= 0.0f)))
      Add(&out, SceneIssueCode::CameraInvalid, c.prim_path,
          "invalid camera clipping/optics");
  }
  for (const RenderVolume& v : scene.volumes) {
    if (v.has_extent && (v.extent_min[0] > v.extent_max[0] ||
                         v.extent_min[1] > v.extent_max[1] ||
                         v.extent_min[2] > v.extent_max[2]))
      Add(&out, SceneIssueCode::VolumeExtentInvalid, v.prim_path,
          "volume extent min > max");
  }

  return out;
}

}} // namespace lightusd::tydra
