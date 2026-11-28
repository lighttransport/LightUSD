// SPDX-License-Identifier: Apache-2.0
#include "raytracing-scene.hh"

#include "tydra/render-converter.hh"
#include "tydra/canonical-mesh.hh"
#include "tydra/kernel/transform.hh"

#include <algorithm>
#include <cmath>

namespace lightusd { namespace tydra {
namespace {

Matrix4 inverse_or_identity(const Matrix4& m, bool* invertible = nullptr) {
  Matrix4 inv = Matrix4::Identity();
  const bool ok = kernel::InvertMatrix4(m.m, inv.m);
  if (invertible) *invertible = ok;
  return ok ? inv : Matrix4::Identity();
}

} // namespace

RaytracingScene BuildRaytracingScene(const RenderScene& scene) {
  RaytracingScene out;
  out.materials = scene.materials;
  out.textures = scene.textures;
  out.images = scene.images;
  out.lights = scene.lights;
  out.cameras = scene.cameras;
  out.working_color_space = scene.working_color_space;
  out.meters_per_unit = scene.meters_per_unit;
  out.up_axis = static_cast<int>(scene.up_axis);

  out.meshes.reserve(scene.meshes.size());
  for (const RenderMesh& m : scene.meshes) {
    RaytracingMesh rm;
    rm.name = m.name; rm.prim_path = m.prim_path;
    CanonicalMesh canonical = BuildCanonicalMesh(m);
    if (!canonical.ok) continue;
    auto pts = canonical.mesh.points.flatten();
    rm.vertices.reserve(pts.size()/3);
    for (size_t i=0;i+2<pts.size();i+=3) rm.vertices.push_back(Float3(pts[i],pts[i+1],pts[i+2]));
    rm.triangles = canonical.indices;
    rm.material_id = m.material_id;
    rm.double_sided = m.double_sided;
    rm.left_handed = m.left_handed;
    rm.has_skin = m.has_skin();
    rm.has_blend_shapes = m.has_blend_shapes();
    rm.bbox_min=m.bbox_min; rm.bbox_max=m.bbox_max; rm.has_bbox=m.has_bbox;
    size_t tri_count = rm.triangles.size()/3;
    rm.triangle_material.resize(tri_count, rm.material_id);
    for (size_t t=0;t<tri_count;++t) rm.triangle_material[t]=rm.material_id;
    for (const auto& range : canonical.material_ranges) {
      const size_t end = std::min<size_t>(tri_count,
          size_t(range.triangle_start) + range.triangle_count);
      for (size_t t=range.triangle_start; t<end; ++t)
        rm.triangle_material[t] = range.material_id;
    }
    // capture before move
    std::vector<uint32_t> tri_indices = rm.triangles;
    std::vector<int32_t> tri_materials = rm.triangle_material;
    out.meshes.push_back(std::move(rm));

    uint32_t mesh_id = static_cast<uint32_t>(out.meshes.size()-1);
    for (size_t t=0;t<tri_count;++t) {
      RaytracingTriangle tri;
      tri.mesh_id=mesh_id; tri.triangle_id=static_cast<uint32_t>(t);
      tri.i0=tri_indices[t*3]; tri.i1=tri_indices[t*3+1]; tri.i2=tri_indices[t*3+2];
      tri.material_id=tri_materials[t]; tri.double_sided=m.double_sided; tri.left_handed=m.left_handed;
      out.triangles.push_back(tri);
    }
  }

  // native + mesh scene nodes
  for (const SceneNode& n : scene.nodes) {
    if (n.data_id < 0) continue;
    if (n.type != NodeType::Mesh) continue;
    RaytracingInstance inst;
    inst.mesh_id = n.data_id; inst.o2w = n.world_transform; inst.w2o = inverse_or_identity(n.world_transform, &inst.invertible);
    inst.visible = n.visible; inst.is_instance = n.is_instance; inst.prototype_path = n.prototype_path;
    out.instances.push_back(inst);
  }
  // PointInstancer draws
  for (const RenderPointInstanceDraw& d : scene.point_instance_draws) {
    RaytracingInstance inst;
    inst.mesh_id = (d.expanded_mesh_id >=0 ? d.expanded_mesh_id : d.mesh_id);
    inst.material_id = d.material_id; inst.o2w = d.transform; inst.w2o = inverse_or_identity(d.transform, &inst.invertible);
    inst.source_index = d.instance_index; inst.is_instance=true;
    out.instances.push_back(inst);
  }
  return out;
}

RaytracingSceneResult ConvertToRaytracingScene(const ::lightusd::Stage& stage, const ConverterConfig& config) {
  RaytracingSceneResult result;
  RenderSceneConverter converter(config);
  ConvertResult cr = converter.Convert(stage);
  if (!cr.success) { result.error = cr.error; return result; }
  result.scene = BuildRaytracingScene(cr.scene);
  result.success = true;
  return result;
}

}} // namespace lightusd::tydra
