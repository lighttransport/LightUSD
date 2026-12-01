// SPDX-License-Identifier: Apache-2.0
#include "render-converter-internal.hh"
#include "render-converter-instance-meshes.hh"
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
namespace lightusd { namespace tydra {
namespace {
template <typename Chunked>

void CopyChunkedArray(const Chunked& src, Chunked* dst) {
  if (!dst) return;
  dst->share_from(src);
}

Float3 TransformPoint(const Matrix4& m, float x, float y, float z) {
  return Float3(
      x * m.m[0] + y * m.m[4] + z * m.m[8] + m.m[12],
      x * m.m[1] + y * m.m[5] + z * m.m[9] + m.m[13],
      x * m.m[2] + y * m.m[6] + z * m.m[10] + m.m[14]);
}

Float3 TransformDirection(const Matrix4& m, float x, float y, float z) {
  Float3 d(
      x * m.m[0] + y * m.m[4] + z * m.m[8],
      x * m.m[1] + y * m.m[5] + z * m.m[9],
      x * m.m[2] + y * m.m[6] + z * m.m[10]);
  const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
  if (len > 1.0e-8f) {
    d.x /= len;
    d.y /= len;
    d.z /= len;
  }
  return d;
}

void CopyVertexAttribute(const VertexAttribute& src, VertexAttribute* dst) {
  if (!dst) return;
  dst->name = src.name;
  dst->format = src.format;
  dst->interpolation = src.interpolation;
  CopyChunkedArray(src.float_data, &dst->float_data);
  CopyChunkedArray(src.int_data, &dst->int_data);
  CopyChunkedArray(src.uint_data, &dst->uint_data);
  CopyChunkedArray(src.indices, &dst->indices);
}

void CopyRenderMeshCommon(const RenderMesh& src, RenderMesh* dst) {
  if (!dst) return;
  CopyChunkedArray(src.face_vertex_counts, &dst->face_vertex_counts);
  CopyChunkedArray(src.face_vertex_indices, &dst->face_vertex_indices);
  CopyChunkedArray(src.texcoords_0, &dst->texcoords_0);
  CopyChunkedArray(src.texcoords_1, &dst->texcoords_1);
  CopyChunkedArray(src.colors, &dst->colors);
  CopyChunkedArray(src.opacities, &dst->opacities);
  CopyChunkedArray(src.triangulated_indices, &dst->triangulated_indices);
  CopyChunkedArray(src.triangulated_face_vertex_indices,
                   &dst->triangulated_face_vertex_indices);
  dst->normals_interp = src.normals_interp;
  dst->tangents_interp = src.tangents_interp;
  dst->texcoords_0_interp = src.texcoords_0_interp;
  dst->texcoords_1_interp = src.texcoords_1_interp;
  dst->colors_interp = src.colors_interp;
  dst->opacities_interp = src.opacities_interp;
  dst->sanitize_dropped_faces = src.sanitize_dropped_faces;
  dst->sanitize_face_remap = src.sanitize_face_remap;
  dst->material_id = src.material_id;
  dst->material_subsets = src.material_subsets;
  dst->is_triangulated = src.is_triangulated;
  dst->implicit_triangle_corners = src.implicit_triangle_corners;
  dst->hole_faces = src.hole_faces;
  dst->left_handed = src.left_handed;
  dst->bbox_min = src.bbox_min;
  dst->bbox_max = src.bbox_max;
  dst->has_bbox = src.has_bbox;

  dst->primvars.reserve(src.primvars.size());
  for (const VertexAttribute& pv : src.primvars) {
    VertexAttribute copy;
    CopyVertexAttribute(pv, &copy);
    dst->primvars.push_back(std::move(copy));
  }

  if (src.skin) {
    dst->skin = std::make_unique<RenderMesh::SkinBinding>();
    CopyChunkedArray(src.skin->joint_indices, &dst->skin->joint_indices);
    CopyChunkedArray(src.skin->joint_weights, &dst->skin->joint_weights);
    dst->skin->influences_per_vertex = src.skin->influences_per_vertex;
    dst->skin->skeleton_id = src.skin->skeleton_id;
    dst->skin->skeleton_path = src.skin->skeleton_path;
    dst->skin->geom_bind_transform = src.skin->geom_bind_transform;
  }

  dst->blend_shapes.reserve(src.blend_shapes.size());
  for (const RenderMesh::BlendShape& bs : src.blend_shapes) {
    RenderMesh::BlendShape copy;
    copy.name = bs.name;
    CopyChunkedArray(bs.point_offsets, &copy.point_offsets);
    CopyChunkedArray(bs.normal_offsets, &copy.normal_offsets);
    copy.point_indices = bs.point_indices;
    copy.weight = bs.weight;
    copy.inbetweens.reserve(bs.inbetweens.size());
    for (const RenderMesh::BlendShape::Inbetween& source : bs.inbetweens) {
      RenderMesh::BlendShape::Inbetween inbetween;
      inbetween.name = source.name;
      inbetween.weight = source.weight;
      CopyChunkedArray(source.point_offsets, &inbetween.point_offsets);
      copy.inbetweens.push_back(std::move(inbetween));
    }
    dst->blend_shapes.push_back(std::move(copy));
  }
}

bool CloneMeshForPointInstance(const RenderMesh& src,
                               const RenderPointInstanceDraw& draw,
                               RenderMesh* dst) {
  if (!dst) return false;
  dst->name = src.name + "_pointInstance_" + std::to_string(draw.instance_index);
  dst->prim_path = src.prim_path + ".pointInstance[" +
                   std::to_string(draw.instance_index) + "]";
  CopyRenderMeshCommon(src, dst);

  dst->points.reserve_exact(src.points.size());
  for (size_t i = 0; i + 2 < src.points.size(); i += 3) {
    const Float3 p = TransformPoint(draw.transform, src.points[i],
                                    src.points[i + 1], src.points[i + 2]);
    dst->points.push_back(p.x);
    dst->points.push_back(p.y);
    dst->points.push_back(p.z);
  }

  dst->normals.reserve_exact(src.normals.size());
  for (size_t i = 0; i + 2 < src.normals.size(); i += 3) {
    const Float3 n = TransformDirection(draw.transform, src.normals[i],
                                        src.normals[i + 1], src.normals[i + 2]);
    dst->normals.push_back(n.x);
    dst->normals.push_back(n.y);
    dst->normals.push_back(n.z);
  }

  dst->tangents.reserve_exact(src.tangents.size());
  for (size_t i = 0; i + 3 < src.tangents.size(); i += 4) {
    const Float3 t = TransformDirection(draw.transform, src.tangents[i],
                                        src.tangents[i + 1], src.tangents[i + 2]);
    dst->tangents.push_back(t.x);
    dst->tangents.push_back(t.y);
    dst->tangents.push_back(t.z);
    dst->tangents.push_back(src.tangents[i + 3]);
  }

  if (dst->point_count() > 0) {
    dst->bbox_min = Float3(1e30f, 1e30f, 1e30f);
    dst->bbox_max = Float3(-1e30f, -1e30f, -1e30f);
    for (size_t i = 0; i + 2 < dst->points.size(); i += 3) {
      dst->bbox_min.x = std::min(dst->bbox_min.x, dst->points[i]);
      dst->bbox_min.y = std::min(dst->bbox_min.y, dst->points[i + 1]);
      dst->bbox_min.z = std::min(dst->bbox_min.z, dst->points[i + 2]);
      dst->bbox_max.x = std::max(dst->bbox_max.x, dst->points[i]);
      dst->bbox_max.y = std::max(dst->bbox_max.y, dst->points[i + 1]);
      dst->bbox_max.z = std::max(dst->bbox_max.z, dst->points[i + 2]);
    }
    dst->has_bbox = true;
  }
  return dst->point_count() == src.point_count();
}


}  // namespace

bool RefreshPointInstanceExpandedMeshes(
    RenderScene* scene, const std::vector<size_t>& changed_meshes,
    std::vector<std::string>* refreshed_paths) {
  if (!scene) return false;
  bool ok = true;
  for (RenderPointInstanceDraw& draw : scene->point_instance_draws) {
    if (draw.mesh_id < 0 || draw.expanded_mesh_id < 0) continue;
    const size_t source = static_cast<size_t>(draw.mesh_id);
    const size_t expanded = static_cast<size_t>(draw.expanded_mesh_id);
    if (source >= scene->meshes.size() || expanded >= scene->meshes.size())
      continue;
    bool affected = false;
    for (size_t index : changed_meshes) {
      if (index == source) {
        affected = true;
        break;
      }
    }
    if (!affected) continue;
    RenderMesh replacement;
    if (!CloneMeshForPointInstance(scene->meshes[source], draw, &replacement)) {
      ok = false;
      continue;
    }
    scene->meshes[expanded] = std::move(replacement);
    if (refreshed_paths) refreshed_paths->push_back(scene->meshes[expanded].prim_path);
  }
  return ok;
}

void RenderSceneConverter::Impl::DuplicatePointInstanceMeshes(RenderScene* scene) {
  if (!scene) return;
  const size_t draw_count = scene->point_instance_draws.size();
  for (size_t draw_id = 0; draw_id < draw_count; ++draw_id) {
    RenderPointInstanceDraw& draw = scene->point_instance_draws[draw_id];
    if (draw.expanded_mesh_id >= 0) continue;
    const RenderMesh* src = scene->get_mesh(draw.mesh_id);
    if (!src) continue;

    // Each clone adds transformed points/normals/tangents (topology is shared
    // copy-on-write); charge that against the cumulative budget.
    const size_t clone_estimate =
        SaturatingMul(src->point_count(), 3 * sizeof(float) +
                                              3 * sizeof(float) +
                                              4 * sizeof(float));
    if (BudgetWouldExceed(clone_estimate, "point-instance duplication")) {
      break;
    }

    RenderMesh expanded;
    if (!CloneMeshForPointInstance(*src, draw, &expanded)) {
      continue;
    }
    const int32_t mesh_id = static_cast<int32_t>(scene->meshes.size());
    scene->mesh_by_path[expanded.prim_path] = mesh_id;
    scene->meshes.push_back(std::move(expanded));
    draw.expanded_mesh_id = mesh_id;
  }
}
}}  // namespace lightusd::tydra
