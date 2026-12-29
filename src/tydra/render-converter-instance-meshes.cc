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
Float3 TransformPoint(const Matrix4& m, float x, float y, float z) {
  return Float3(
      x * m.m[0] + y * m.m[4] + z * m.m[8] + m.m[12],
      x * m.m[1] + y * m.m[5] + z * m.m[9] + m.m[13],
      x * m.m[2] + y * m.m[6] + z * m.m[10] + m.m[14]);
}

// `m` is a row-major 3x3 (row vectors); returns a unit vector.
Float3 TransformDirection(const float m[9], float x, float y, float z) {
  Float3 d(x * m[0] + y * m[3] + z * m[6],
           x * m[1] + y * m[4] + z * m[7],
           x * m[2] + y * m[5] + z * m[8]);
  const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
  if (len > 1.0e-8f) {
    d.x /= len;
    d.y /= len;
    d.z /= len;
  }
  return d;
}

// Cofactor matrix of the upper 3x3, scaled to a largest entry of 1: the
// inverse transpose up to a factor with the determinant's sign, defined for
// singular (flattening) instances too. Returns the determinant.
float NormalMatrix(const Matrix4& m, float out[9]) {
  const float a = m.m[0], b = m.m[1], c = m.m[2];
  const float d = m.m[4], e = m.m[5], f = m.m[6];
  const float g = m.m[8], h = m.m[9], i = m.m[10];
  const float det = a * (e * i - f * h) + b * (f * g - d * i) +
                    c * (d * h - e * g);
  out[0] = e * i - f * h; out[1] = f * g - d * i; out[2] = d * h - e * g;
  out[3] = c * h - b * i; out[4] = a * i - c * g; out[5] = b * g - a * h;
  out[6] = b * f - c * e; out[7] = c * d - a * f; out[8] = a * e - b * d;
  // Products of small scales would fall below the normalization threshold.
  float largest = 0.0f;
  for (int k = 0; k < 9; ++k) largest = std::max(largest, std::fabs(out[k]));
  if (largest > 0.0f) {
    for (int k = 0; k < 9; ++k) out[k] /= largest;
  }
  return det;
}

// Reverses the winding of the clone's triangles. The authored topology stays
// shared with the source; `left_handed` says how it is wound.
bool FlipWinding(RenderMesh* mesh) {
  mesh->left_handed = !mesh->left_handed;
  UInt32Chunked* arrays[] = {&mesh->triangulated_indices,
                             &mesh->triangulated_face_vertex_indices};
  for (UInt32Chunked* corners : arrays) {
    // Allocate explicitly: mutable_at on shared storage aborts if detaching
    // fails. The exact allocation also matches the preflight charge.
    UInt32Chunked flipped;
    if (!flipped.reserve_exact(corners->size())) return false;
    size_t i = 0;
    for (; i + 2 < corners->size(); i += 3) {
      flipped.push_back((*corners)[i]);
      flipped.push_back((*corners)[i + 2]);
      flipped.push_back((*corners)[i + 1]);
    }
    for (; i < corners->size(); ++i) flipped.push_back((*corners)[i]);
    *corners = std::move(flipped);
  }
  if (!mesh->tangents_triangulated) return true;
  // These follow the triangle corners swapped above.
  for (size_t i = 0; i + 11 < mesh->tangents.size(); i += 12) {
    for (size_t c = 0; c < 4; ++c) {
      const float second = mesh->tangents[i + 4 + c];
      mesh->tangents.mutable_at(i + 4 + c) = mesh->tangents[i + 8 + c];
      mesh->tangents.mutable_at(i + 8 + c) = second;
    }
  }
  return true;
}

bool CloneMeshForPointInstance(const RenderMesh& src,
                               const RenderPointInstanceDraw& draw,
                               const std::string& path, RenderMesh* dst) {
  if (!dst) return false;
  // A plain copy shares the arrays copy-on-write and cannot miss a field. Only
  // the skin is by pointer, and the joint remap writes to it per mesh.
  *dst = src;
  if (src.skin) dst->skin = std::make_shared<RenderMesh::SkinBinding>(*src.skin);
  dst->points = FloatChunked();
  dst->normals = FloatChunked();
  dst->tangents = FloatChunked();
  dst->name = src.name + "_pointInstance_" + std::to_string(draw.instance_index);
  dst->prim_path = path;
  float normal_matrix[9];
  const bool mirrored = NormalMatrix(draw.transform, normal_matrix) < 0.0f;
  const float side = mirrored ? -1.0f : 1.0f;

  if (!dst->points.reserve_exact(src.points.size())) return false;
  for (size_t i = 0; i + 2 < src.points.size(); i += 3) {
    const Float3 p = TransformPoint(draw.transform, src.points[i],
                                    src.points[i + 1], src.points[i + 2]);
    dst->points.push_back(p.x);
    dst->points.push_back(p.y);
    dst->points.push_back(p.z);
  }

  if (!dst->normals.reserve_exact(src.normals.size())) return false;
  for (size_t i = 0; i + 2 < src.normals.size(); i += 3) {
    // The cofactors carry the determinant's sign; divide it out again.
    const Float3 n = TransformDirection(
        normal_matrix, side * src.normals[i], side * src.normals[i + 1],
        side * src.normals[i + 2]);
    dst->normals.push_back(n.x);
    dst->normals.push_back(n.y);
    dst->normals.push_back(n.z);
  }

  const Matrix4& m = draw.transform;
  const float linear[9] = {m.m[0], m.m[1], m.m[2], m.m[4], m.m[5],
                           m.m[6], m.m[8], m.m[9], m.m[10]};
  if (!dst->tangents.reserve_exact(src.tangents.size())) return false;
  for (size_t i = 0; i + 3 < src.tangents.size(); i += 4) {
    const Float3 t = TransformDirection(linear, src.tangents[i],
                                        src.tangents[i + 1], src.tangents[i + 2]);
    dst->tangents.push_back(t.x);
    dst->tangents.push_back(t.y);
    dst->tangents.push_back(t.z);
    dst->tangents.push_back(side * src.tangents[i + 3]);
  }
  if (mirrored && !FlipWinding(dst)) return false;

  // Limit-surface patches: Bezier control points transform like points.
  for (size_t i = 0; i + 2 < dst->subd_bezier.size(); i += 3) {
    float* p = &dst->subd_bezier[i];
    const Float3 q = TransformPoint(draw.transform, p[0], p[1], p[2]);
    p[0] = q.x; p[1] = q.y; p[2] = q.z;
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

size_t PointInstanceCloneBytes(const RenderMesh& mesh, bool mirrored) {
  size_t bytes = sizeof(RenderMesh);
  auto charge = [&](const auto& values) {
    bytes = SaturatingAdd(bytes, SaturatingMul(values.size(), sizeof(values[0])));
  };
  charge(mesh.points);
  charge(mesh.normals);
  charge(mesh.tangents);
  if (mirrored) {
    charge(mesh.triangulated_indices);
    charge(mesh.triangulated_face_vertex_indices);
  }
  charge(mesh.face_triangle_offsets);
  charge(mesh.subdivision_face_source);
  charge(mesh.sanitize_face_remap);
  charge(mesh.hole_faces);
  charge(mesh.subd_bezier);
  charge(mesh.subd_patches);
  charge(mesh.subd_transition);
  charge(mesh.primvars);
  charge(mesh.material_subsets);
  charge(mesh.blend_shapes);
  for (const auto& shape : mesh.blend_shapes) {
    charge(shape.point_indices);
    charge(shape.inbetweens);
  }
  if (mesh.skin) {
    bytes = SaturatingAdd(bytes, sizeof(RenderMesh::SkinBinding));
    charge(mesh.skin->mesh_joint_order);
  }
  return bytes;
}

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
    if (!CloneMeshForPointInstance(scene->meshes[source], draw,
                                   scene->meshes[expanded].prim_path, &replacement)) {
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
  if (!draw_count) return;
  budget_accounted_bytes_ = std::max(budget_accounted_bytes_, scene->memory_usage());
  for (size_t draw_id = 0; draw_id < draw_count; ++draw_id) {
    RenderPointInstanceDraw& draw = scene->point_instance_draws[draw_id];
    if (draw.expanded_mesh_id >= 0) continue;
    const RenderMesh* src = scene->get_mesh(draw.mesh_id);
    if (!src) continue;

    const auto* owner = scene->get_point_instancer(draw.point_instancer_id);
    if (!owner || draw_id < owner->draw_start) continue;
    const std::string path = src->prim_path + ".pointInstance[" +
        owner->prim_path + "," + std::to_string(draw.instance_index) + "," +
        std::to_string(draw_id - owner->draw_start) + "]";
    float normal_matrix[9];
    const bool mirrored = NormalMatrix(draw.transform, normal_matrix) < 0.0f;
    const size_t clone_estimate = SaturatingAdd(
        PointInstanceCloneBytes(*src, mirrored), SaturatingMul(2, path.size()));
    if (BudgetWouldExceed(clone_estimate, "point-instance duplication")) {
      break;
    }

    RenderMesh expanded;
    if (!CloneMeshForPointInstance(*src, draw, path, &expanded)) {
      AddWarning("Failed to allocate point-instance mesh " + path);
      break;
    }
    const int32_t mesh_id = static_cast<int32_t>(scene->meshes.size());
    scene->mesh_by_path[expanded.prim_path] = mesh_id;
    scene->meshes.push_back(std::move(expanded));
    draw.expanded_mesh_id = mesh_id;
  }
}
}}  // namespace lightusd::tydra
