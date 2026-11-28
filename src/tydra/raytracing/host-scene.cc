// SPDX-License-Identifier: Apache-2.0
#include "host-scene.hh"

#include <cmath>

#include "tydra/kernel/transform.hh"
#include "tydra/raytracing/raytracing-scene.hh"
#include "tydra/canonical-mesh.hh"

namespace lightusd { namespace tydra {

namespace {
HostPrototypeMesh BuildPrototypeMesh(const CanonicalMesh& canonical) {
  HostPrototypeMesh out;
  const auto pts = canonical.mesh.points.flatten();
  const auto nrms = canonical.mesh.normals.flatten();
  const auto uvs = canonical.mesh.texcoords_0.flatten();
  const auto cols = canonical.mesh.colors.flatten();
  const auto tans = canonical.mesh.tangents.flatten();
  const size_t np = canonical.mesh.point_count();
  const bool has_normals = nrms.size() == np * 3;
  const bool has_uvs = uvs.size() == np * 2;
  const size_t color_comps =
      cols.size() == np * 4 ? 4 : (cols.size() == np * 3 ? 3 : 0);
  const bool has_tangents = tans.size() == np * 4;
  const size_t tri_count = canonical.indices.size() / 3;
  out.positions.reserve(tri_count * 9);
  out.normals.reserve(tri_count * 9);
  out.uvs.reserve(tri_count * 6);
  out.colors.reserve(tri_count * 12);
  out.tangents.reserve(tri_count * 12);
  out.material.reserve(tri_count);
  out.face.reserve(tri_count);
  auto material_for = [&](uint32_t tri) {
    for (const auto& r : canonical.material_ranges)
      if (tri >= r.triangle_start && tri < r.triangle_start + r.triangle_count)
        return r.material_id;
    return canonical.mesh.material_id;
  };
  for (uint32_t tri = 0; tri < tri_count; ++tri) {
    for (int k = 0; k < 3; ++k) {
      const uint32_t vi = canonical.indices[tri * 3 + k];
      const size_t p3 = size_t(vi) * 3;
      for (int c = 0; c < 3; ++c)
        out.positions.push_back(p3 + 2 < pts.size() ? pts[p3 + c] : 0.0f);
      for (int c = 0; c < 3; ++c)
        out.normals.push_back(has_normals ? nrms[p3 + c] : 0.0f);
      out.uvs.push_back(has_uvs ? uvs[size_t(vi) * 2 + 0] : 0.0f);
      out.uvs.push_back(has_uvs ? uvs[size_t(vi) * 2 + 1] : 0.0f);
      const size_t cb = size_t(vi) * color_comps;
      out.colors.push_back(color_comps ? cols[cb + 0] : 1.0f);
      out.colors.push_back(color_comps ? cols[cb + 1] : 1.0f);
      out.colors.push_back(color_comps ? cols[cb + 2] : 1.0f);
      out.colors.push_back(color_comps == 4 ? cols[cb + 3] : 1.0f);
      for (int c = 0; c < 4; ++c)
        out.tangents.push_back(has_tangents ? tans[size_t(vi) * 4 + c] : 0.0f);
    }
    out.material.push_back(material_for(tri));
    out.face.push_back(canonical.corner_map.size() == canonical.indices.size()
                           ? canonical.corner_map[tri * 3] : tri);
  }
  std::vector<kernel::Triangle> tris;
  tris.reserve(out.triangle_count());
  for (size_t t = 0; t < out.triangle_count(); ++t) {
    kernel::Triangle tri;
    for (int k = 0; k < 3; ++k)
      for (int c = 0; c < 3; ++c)
        (k == 0 ? tri.v0[c] : (k == 1 ? tri.v1[c] : tri.v2[c])) =
            out.positions[t * 9 + k * 3 + c];
    tri.material_id = out.material[t];
    tri.double_sided = canonical.mesh.double_sided;
    tris.push_back(tri);
  }
  out.triangles = tris;
  out.bvh = kernel::BuildBvh(tris);
  return out;
}
} // namespace

HostScene BuildHostScene(const RenderScene& scene) {
  HostScene out;
  RaytracingScene rt = BuildRaytracingScene(scene);
  out.source_mesh_count = rt.meshes.size();
  out.instances.reserve(rt.instances.size());
  for (const RaytracingInstance& inst : rt.instances) {
    HostSceneInstance h;
    h.mesh_id = inst.mesh_id < 0 ? 0u : static_cast<uint32_t>(inst.mesh_id);
    h.material_id = inst.material_id;
    h.o2w = inst.o2w;
    h.visible = inst.visible;
    h.invertible = inst.invertible;
    out.instances.push_back(h);
  }
  // Instance the canonical triangles into world space (HostScene is a BVH
  // acceleration structure, not a prototype table).
  for (const RaytracingInstance& inst : rt.instances) {
    if (!inst.visible || inst.mesh_id < 0 ||
        static_cast<size_t>(inst.mesh_id) >= rt.meshes.size()) continue;
    const RaytracingMesh& mesh = rt.meshes[static_cast<size_t>(inst.mesh_id)];
    const size_t base = out.triangles.size();
    out.triangles.reserve(base + mesh.triangles.size() / 3);
    const Matrix4& m = inst.o2w;
    for (size_t t = 0; t + 2 < mesh.triangles.size(); t += 3) {
      kernel::Triangle tri;
      const Float3& v0 = mesh.vertices[mesh.triangles[t + 0]];
      const Float3& v1 = mesh.vertices[mesh.triangles[t + 1]];
      const Float3& v2 = mesh.vertices[mesh.triangles[t + 2]];
      float p[3];
      kernel::TransformPoint(m.m, v0.x, v0.y, v0.z, p);
      tri.v0[0] = p[0]; tri.v0[1] = p[1]; tri.v0[2] = p[2];
      kernel::TransformPoint(m.m, v1.x, v1.y, v1.z, p);
      tri.v1[0] = p[0]; tri.v1[1] = p[1]; tri.v1[2] = p[2];
      kernel::TransformPoint(m.m, v2.x, v2.y, v2.z, p);
      tri.v2[0] = p[0]; tri.v2[1] = p[1]; tri.v2[2] = p[2];
      tri.material_id = inst.material_id >= 0
                            ? inst.material_id
                            : (t / 3 < mesh.triangle_material.size()
                                   ? mesh.triangle_material[t / 3]
                                   : mesh.material_id);
      tri.double_sided = mesh.double_sided;
      out.triangles.push_back(tri);
    }
  }
  CanonicalRenderScene canonical = BuildCanonicalRenderScene(scene);
  if (canonical.ok) {
    out.prototypes.reserve(canonical.meshes.size());
    for (const CanonicalMesh& m : canonical.meshes)
      out.prototypes.push_back(BuildPrototypeMesh(m));
  }
  out.triangle_count = out.triangles.size();
  out.bvh = kernel::BuildBvh(out.triangles);
  return out;
}

bool VerifyHostSceneParity(const HostScene& scene,
                           const std::vector<kernel::Ray>& rays,
                           float epsilon, size_t* mismatches) noexcept {
  return kernel::VerifyRayParity(scene.triangles, scene.bvh, rays, epsilon,
                                 mismatches);
}

bool VerifyHostPrototypeParity(const HostScene& scene,
                               const std::vector<kernel::Ray>& rays,
                               float epsilon, size_t* mismatches) noexcept {
  size_t bad = 0;
  for (const HostPrototypeMesh& proto : scene.prototypes) {
    std::vector<kernel::Triangle> tris;
    tris.reserve(proto.triangle_count());
    for (size_t t = 0; t < proto.triangle_count(); ++t) {
      kernel::Triangle tri;
      for (int k = 0; k < 3; ++k)
        for (int c = 0; c < 3; ++c)
          (k == 0 ? tri.v0[c] : (k == 1 ? tri.v1[c] : tri.v2[c])) =
              proto.positions[t * 9 + k * 3 + c];
      tri.material_id = proto.material.empty() ? -1 : proto.material[t];
      tris.push_back(tri);
    }
    size_t local = 0;
    if (!kernel::VerifyRayParity(tris, proto.bvh, rays, epsilon, &local))
      bad += local == 0 ? 1 : local;
  }
  if (mismatches) *mismatches = bad;
  return bad == 0;
}

}} // namespace lightusd::tydra
