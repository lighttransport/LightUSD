// SPDX-License-Identifier: Apache-2.0
// Corpus-wide RenderScene/RenderMesh validation over real fixtures.
#include <cassert>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "load-usd.hh"
#include "tydra/canonical-mesh.hh"
#include "tydra/render-converter.hh"
#include "tydra/render-mesh-validate.hh"
#include "tydra/render-scene-validate.hh"
#include "tydra/raytracing/host-scene.hh"
#include "tydra/raytracing/raytracing-scene.hh"
#include "tydra/kernel/transform.hh"

using namespace lightusd::tydra;

namespace {

std::vector<kernel::Ray> BoundsRays(const float lo[3], const float hi[3]) {
  std::vector<kernel::Ray> rays;
  float extent = 0.0f;
  for (int c = 0; c < 3; ++c) extent = std::max(extent, hi[c] - lo[c]);
  if (!(extent > 0.0f)) return rays;
  float center[3];
  for (int c = 0; c < 3; ++c) center[c] = 0.5f * (lo[c] + hi[c]);
  const float radius = 0.5f * extent;
  const float dirs[26][3] = {
      {1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1},
      {1,1,0},{-1,1,0},{1,-1,0},{-1,-1,0},
      {1,0,1},{-1,0,1},{1,0,-1},{-1,0,-1},
      {0,1,1},{0,-1,1},{0,1,-1},{0,-1,-1},
      {1,1,1},{-1,1,1},{1,-1,1},{-1,-1,1},
      {1,1,-1},{-1,1,-1},{1,-1,-1},{-1,-1,-1}};
  for (const auto& d : dirs) {
    float len = std::sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
    kernel::Ray r;
    for (int c = 0; c < 3; ++c) {
      r.direction[c] = d[c] / len;
      r.origin[c] = center[c] - r.direction[c] * (radius * 2.5f + 1e-3f);
    }
    rays.push_back(r);
    kernel::Ray inside = r;
    for (int c = 0; c < 3; ++c) inside.origin[c] = center[c];
    rays.push_back(inside);
  }
  return rays;
}

}  // namespace

int main() {
  const std::vector<std::string> fixtures = {
      "cube.usda",
      "instancing-001.usda",
      "usdskel-001.usda",
      "skelanimation-full-001.usda",
      "blendshape-full-001.usda",
      "inbetween-blendshape-001.usda",
      "ue-skinned-blendshape.usda",
      "pointinstancer-full-001.usda",
      "pointinstancer-expand-001.usda",
      "points-full-001.usda",
      "lusdview-gaussian-points.usda",
      "curves.usda",
      "view-control-instanced-curves.usda",
      "primvar-interpolation-001.usda",
      "render_vol_placeholder.usda",
      "gsplat-schema-sh-degrees.usda",
      "usdlux_advanced_features.usda",
      "dome-light-1.usda",
      "lusdrender-backplate-001.usda",
      "lusdview-raster-shadow.usda",
  };
  size_t converted = 0;
  size_t meshes = 0;
  size_t volumes = 0;
  size_t particle_fields = 0;
  size_t lights = 0;
  size_t cameras = 0;
  for (const std::string& name : fixtures) {
    const std::string path = std::string(LIGHTUSD_TEST_USDA_DIR) + "/" + name;
    lightusd::Stage stage;
    std::string warn, err;
    if (!lightusd::LoadUSDComposed(path, &stage, &warn, &err)) {
      std::cerr << name << ": load failed: " << err << "\n";
      return 1;
    }
    ConverterConfig cfg;
    cfg.material.load_textures = false;
    cfg.material.allow_missing_textures = true;
    RenderSceneConverter converter(cfg);
    ConvertResult result = converter.Convert(stage);
    if (!result.success) {
      std::cerr << name << ": convert failed: " << result.error << "\n";
      return 1;
    }
    const RenderSceneValidation scene_validation = ValidateRenderScene(result.scene);
    if (!scene_validation.ok) {
      std::cerr << name << ": scene validation failed\n";
      for (const auto& issue : scene_validation.issues)
        std::cerr << "  code=" << int(issue.code) << " path=" << issue.path
                  << " msg=" << issue.message << "\n";
      return 1;
    }
    volumes += result.scene.volumes.size();
    particle_fields += result.scene.particle_fields.size();
    lights += result.scene.lights.size();
    cameras += result.scene.cameras.size();
    if (name == "render_vol_placeholder.usda") assert(!result.scene.volumes.empty());
    if (name == "gsplat-schema-sh-degrees.usda")
      assert(!result.scene.particle_fields.empty());
    if (name == "usdlux_advanced_features.usda" ||
        name == "dome-light-1.usda" || name == "lusdview-raster-shadow.usda")
      assert(!result.scene.lights.empty());
    if (name == "lusdrender-backplate-001.usda" ||
        name == "lusdview-raster-shadow.usda")
      assert(!result.scene.cameras.empty());
    CanonicalRenderScene canonical_scene = BuildCanonicalRenderScene(result.scene);
    if (!canonical_scene.ok) {
      std::cerr << name << ": scene canonicalization failed: "
                << canonical_scene.error << "\n";
      return 1;
    }
    assert(canonical_scene.meshes.size() == result.scene.meshes.size());
    // Canonical mesh triangles must exactly reproduce the authored point
    // positions (via corner_map), and HostScene prototypes must be exact
    // slices of the canonical triangle buffers.
    HostScene host_scene = BuildHostScene(result.scene);
    assert(host_scene.prototypes.size() == canonical_scene.meshes.size());
    for (size_t i = 0; i < result.scene.meshes.size(); ++i) {
      const RenderMeshValidation mesh_validation =
          ValidateRenderMesh(result.scene.meshes[i]);
      if (!mesh_validation.ok) {
        std::cerr << name << ": mesh " << i << " validation failed\n";
        for (const auto& issue : mesh_validation.issues)
          std::cerr << "  code=" << int(issue.code)
                    << " msg=" << issue.message << "\n";
        return 1;
      }
      CanonicalMesh canonical = BuildCanonicalMesh(result.scene.meshes[i]);
      if (!canonical.ok) {
        std::cerr << name << ": mesh " << i
                  << " canonical view failed: " << canonical.error << "\n";
        return 1;
      }
      assert(canonical.indices.size() % 3 == 0);
      assert(canonical.corner_map.size() == canonical.indices.size());
      assert(!canonical.material_ranges.empty());
      for (const auto& range : canonical.material_ranges)
        assert(range.triangle_start + range.triangle_count <=
               canonical.triangle_count());
      const auto pts = canonical.mesh.points.flatten();
      const auto src_pts = result.scene.meshes[i].points.flatten();
      const auto src_corners =
          result.scene.meshes[i].face_vertex_indices.flatten();
      assert(pts.size() == canonical.mesh.point_count() * 3);
      for (size_t c = 0; c < canonical.corner_map.size(); ++c) {
        const uint32_t vi = canonical.indices[c];
        const uint32_t authored = canonical.corner_map[c];
        assert(authored < src_corners.size());
        const uint32_t src_point = src_corners[authored];
        for (int k = 0; k < 3; ++k) {
          assert(std::fabs(pts[size_t(vi) * 3 + k] -
                           src_pts[size_t(src_point) * 3 + k]) < 1e-6f);
        }
      }
      // Material/primvar metadata parity against a fresh legacy
      // triangulation (the canonical mesh must not alter authored subsets).
      RenderMesh legacy = result.scene.meshes[i];
      if (!legacy.is_triangulated) {
        RenderSceneConverter triangulator;
        assert(triangulator.TriangulateMesh(&legacy));
      }
      assert(canonical.mesh.primvars.size() == legacy.primvars.size());
      for (size_t j = 0; j < legacy.primvars.size(); ++j) {
        const VertexAttribute& a = canonical.mesh.primvars[j];
        const VertexAttribute& b = legacy.primvars[j];
        assert(a.name == b.name);
        if (b.interpolation != Interpolation::Vertex || !b.indices.empty())
          continue;
        const size_t nleg = legacy.point_count();
        if (nleg == 0) continue;
        if (!b.float_data.empty()) {
          const size_t comps = b.float_data.size() / nleg;
          const auto cf = a.float_data.flatten();
          const auto bf = b.float_data.flatten();
          if (a.float_data.size() == canonical.mesh.point_count() * comps) {
            for (size_t c = 0; c < canonical.corner_map.size(); ++c) {
              const uint32_t vi = canonical.indices[c];
              const uint32_t authored = canonical.corner_map[c];
              assert(authored < src_corners.size());
              const uint32_t src_point = src_corners[authored];
              for (size_t k = 0; k < comps; ++k)
                assert(cf[size_t(vi) * comps + k] ==
                       bf[size_t(src_point) * comps + k]);
            }
          }
        }
      }
      if (!legacy.material_subsets.empty()) {
        assert(canonical.material_ranges.size() ==
               legacy.material_subsets.size());
        for (size_t j = 0; j < legacy.material_subsets.size(); ++j) {
          const auto& a = canonical.material_ranges[j];
          const auto& b = legacy.material_subsets[j];
          assert(a.triangle_start == b.face_start);
          assert(a.triangle_count == b.face_count);
          assert(a.material_id == b.material_id);
          assert(a.name == b.name);
        }
      }
      const HostPrototypeMesh& proto = host_scene.prototypes[i];
      assert(proto.triangle_count() == canonical.triangle_count());
      assert(proto.positions.size() == canonical.triangle_count() * 9);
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
      auto material_for = [&](uint32_t tri) {
        for (const auto& range : canonical.material_ranges)
          if (tri >= range.triangle_start &&
              tri < range.triangle_start + range.triangle_count)
            return range.material_id;
        return canonical.mesh.material_id;
      };
      for (uint32_t tri = 0; tri < canonical.triangle_count(); ++tri) {
        for (int k = 0; k < 3; ++k) {
          const uint32_t vi = canonical.indices[tri * 3 + k];
          for (int c = 0; c < 3; ++c) {
            assert(proto.positions[tri * 9 + k * 3 + c] ==
                   pts[size_t(vi) * 3 + c]);
            assert(proto.triangles[tri].v0[c] ==
                   proto.positions[tri * 9 + c]);
            assert(proto.normals[tri * 9 + k * 3 + c] ==
                   (has_normals ? nrms[size_t(vi) * 3 + c] : 0.0f));
          }
          assert(proto.uvs[tri * 6 + k * 2 + 0] ==
                 (has_uvs ? uvs[size_t(vi) * 2 + 0] : 0.0f));
          assert(proto.uvs[tri * 6 + k * 2 + 1] ==
                 (has_uvs ? uvs[size_t(vi) * 2 + 1] : 0.0f));
          const size_t cb = size_t(vi) * color_comps;
          assert(proto.colors[tri * 12 + k * 4 + 0] ==
                 (color_comps ? cols[cb + 0] : 1.0f));
          assert(proto.colors[tri * 12 + k * 4 + 1] ==
                 (color_comps ? cols[cb + 1] : 1.0f));
          assert(proto.colors[tri * 12 + k * 4 + 2] ==
                 (color_comps ? cols[cb + 2] : 1.0f));
          assert(proto.colors[tri * 12 + k * 4 + 3] ==
                 (color_comps == 4 ? cols[cb + 3] : 1.0f));
          for (int c = 0; c < 4; ++c)
            assert(proto.tangents[tri * 12 + k * 4 + c] ==
                   (has_tangents ? tans[size_t(vi) * 4 + c] : 0.0f));
        }
        assert(proto.material[tri] == material_for(tri));
        assert(proto.face[tri] == canonical.corner_map[tri * 3]);
      }
      ++meshes;
    }
    // World-space instance parity: HostScene triangles must match the legacy
    // RaytracingScene projection transformed by each instance o2w.
    RaytracingScene rt = BuildRaytracingScene(result.scene);
    assert(host_scene.source_mesh_count == rt.meshes.size());
    assert(host_scene.instances.size() == rt.instances.size());
    for (size_t ii = 0; ii < rt.instances.size(); ++ii) {
      const RaytracingInstance& inst = rt.instances[ii];
      const HostSceneInstance& h = host_scene.instances[ii];
      assert(h.mesh_id == (inst.mesh_id < 0 ? 0u
                                           : static_cast<uint32_t>(inst.mesh_id)));
      assert(h.material_id == inst.material_id);
      assert(h.visible == inst.visible);
      assert(h.invertible == inst.invertible);
      for (int c = 0; c < 16; ++c) assert(h.o2w.m[c] == inst.o2w.m[c]);
    }
    size_t world_tri = 0;
    for (const RaytracingInstance& inst : rt.instances) {
      if (!inst.visible || inst.mesh_id < 0 ||
          static_cast<size_t>(inst.mesh_id) >= rt.meshes.size())
        continue;
      const RaytracingMesh& mesh = rt.meshes[static_cast<size_t>(inst.mesh_id)];
      for (size_t t = 0; t + 2 < mesh.triangles.size(); t += 3) {
        const Float3& v0 = mesh.vertices[mesh.triangles[t + 0]];
        const Float3& v1 = mesh.vertices[mesh.triangles[t + 1]];
        const Float3& v2 = mesh.vertices[mesh.triangles[t + 2]];
        float p[3];
        kernel::TransformPoint(inst.o2w.m, v0.x, v0.y, v0.z, p);
        for (int c = 0; c < 3; ++c)
          assert(host_scene.triangles[world_tri].v0[c] == p[c]);
        kernel::TransformPoint(inst.o2w.m, v1.x, v1.y, v1.z, p);
        for (int c = 0; c < 3; ++c)
          assert(host_scene.triangles[world_tri].v1[c] == p[c]);
        kernel::TransformPoint(inst.o2w.m, v2.x, v2.y, v2.z, p);
        for (int c = 0; c < 3; ++c)
          assert(host_scene.triangles[world_tri].v2[c] == p[c]);
        const int32_t expected_material =
            inst.material_id >= 0
                ? inst.material_id
                : (t / 3 < mesh.triangle_material.size()
                       ? mesh.triangle_material[t / 3]
                       : mesh.material_id);
        assert(host_scene.triangles[world_tri].material_id == expected_material);
        ++world_tri;
      }
    }
    assert(world_tri == host_scene.triangles.size());
    assert(host_scene.triangle_count == host_scene.triangles.size());
    // BVH parity over generated rays (world + per-prototype local space).
    size_t mismatches = 0;
    if (!host_scene.triangles.empty()) {
      float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
      for (const kernel::Triangle& t : host_scene.triangles) {
        const float* vs[3] = {t.v0, t.v1, t.v2};
        for (int k = 0; k < 3; ++k)
          for (int c = 0; c < 3; ++c) {
            lo[c] = std::min(lo[c], vs[k][c]);
            hi[c] = std::max(hi[c], vs[k][c]);
          }
      }
      const auto world_rays = BoundsRays(lo, hi);
      mismatches = 1;
      assert(VerifyHostSceneParity(host_scene, world_rays, 1e-4f,
                                   &mismatches));
      assert(mismatches == 0);
    }
    std::vector<kernel::Ray> proto_rays;
    for (const HostPrototypeMesh& proto : host_scene.prototypes) {
      if (proto.triangle_count() == 0) continue;
      float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
      for (size_t i3 = 0; i3 + 2 < proto.positions.size(); i3 += 3)
        for (int c = 0; c < 3; ++c) {
          lo[c] = std::min(lo[c], proto.positions[i3 + c]);
          hi[c] = std::max(hi[c], proto.positions[i3 + c]);
        }
      const auto local = BoundsRays(lo, hi);
      proto_rays.insert(proto_rays.end(), local.begin(), local.end());
    }
    if (!host_scene.prototypes.empty() && !proto_rays.empty()) {
      mismatches = 1;
      assert(VerifyHostPrototypeParity(host_scene, proto_rays, 1e-4f,
                                       &mismatches));
      assert(mismatches == 0);
    }
    ++converted;
  }
  assert(converted == fixtures.size());
  assert(volumes > 0 && particle_fields > 0 && lights > 0 && cameras > 0);
  std::cout << "test_render_scene_corpus OK (" << converted << " scenes, "
            << meshes << " meshes, " << volumes << " volumes, "
            << particle_fields << " particle fields, " << lights
            << " lights, " << cameras << " cameras)\n";
  return 0;
}
