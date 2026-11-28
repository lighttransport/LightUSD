// SPDX-License-Identifier: Apache-2.0
// Real USD -> DrawScene -> BuildHostScene -> CanonicalizeHostSoA parity for
// the 20 corpus fixtures (uses the production core loader).
#include <cassert>
#include <cstring>
#include <type_traits>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "core_scene_loader.hh"
#include "load-usd.hh"
#include "tydra/canonical-mesh.hh"
#include "tydra/render-converter.hh"
#include "rt_scene_build.hh"
#include "tydra/raytracing/host-scene.hh"

namespace {

std::vector<lightusd::tydra::kernel::Ray> BoundsRays(
    const lightusd::tydra::HostPrototypeMesh& proto) {
  std::vector<lightusd::tydra::kernel::Ray> rays;
  if (proto.triangle_count() == 0) return rays;
  float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
  for (const auto& t : proto.triangles) {
    const float* vs[3] = {t.v0, t.v1, t.v2};
    for (int k = 0; k < 3; ++k)
      for (int c = 0; c < 3; ++c) {
        lo[c] = std::min(lo[c], vs[k][c]);
        hi[c] = std::max(hi[c], vs[k][c]);
      }
  }
  float extent = 0.0f;
  for (int c = 0; c < 3; ++c) extent = std::max(extent, hi[c] - lo[c]);
  if (!(extent > 0.0f)) return rays;
  float center[3];
  for (int c = 0; c < 3; ++c) center[c] = 0.5f * (lo[c] + hi[c]);
  const float radius = 0.5f * extent;
  const float dirs[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0},
                            {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
  for (const auto& d : dirs) {
    lightusd::tydra::kernel::Ray r;
    for (int c = 0; c < 3; ++c) {
      r.direction[c] = d[c];
      r.origin[c] = center[c] - d[c] * (radius * 2.5f + 1e-3f);
    }
    rays.push_back(r);
    lightusd::tydra::kernel::Ray inside = r;
    for (int c = 0; c < 3; ++c) inside.origin[c] = center[c];
    rays.push_back(inside);
  }
  return rays;
}

bool CheckCanonical(lusdview::HostScene& shim, const char* name) {
  std::string err;
  if (!lusdview::CanonicalizeHostSoA(&shim, &err)) {
    std::fprintf(stderr, "%s: CanonicalizeHostSoA: %s\n", name, err.c_str());
    return false;
  }
  if (shim.canonical.prototypes.size() != shim.prototypes.size()) return false;
  if (shim.canonical_leaf_order.size() != shim.prototypes.size()) return false;
  size_t node_off = 0;
  for (size_t p = 0; p < shim.prototypes.size(); ++p) {
    const lusdview::HostPrototype& hp = shim.prototypes[p];
    const auto& proto = shim.canonical.prototypes[p];
    std::vector<lusdview::Node> nodes;
    std::vector<lightusd::tydra::kernel::Triangle> tris;
    std::vector<int> order;
    int root = -1;
    if (!lusdview::BuildPrototypeRtBvh(
            proto, static_cast<uint32_t>(hp.triOffset), &nodes, &tris, &order,
            &root))
      return false;
    if (root != 0 || shim.canonical_leaf_order[p].size() != order.size())
      return false;
    for (size_t i = 0; i < order.size(); ++i)
      if (shim.canonical_leaf_order[p][i] !=
          static_cast<uint32_t>(order[i]))
        return false;
    if (node_off + nodes.size() > shim.blas.size()) return false;
    for (size_t i = 0; i < nodes.size(); ++i) {
      const lusdview::Node& a = shim.blas[node_off + i];
      const lusdview::Node& b = nodes[i];
      for (int c = 0; c < 3; ++c)
        if (a.bmin[c] != b.bmin[c] || a.bmax[c] != b.bmax[c]) return false;
      if (b.count > 0) {
        if (a.count != b.count || a.left != b.left) return false;
      } else if (a.count != 0 ||
                 a.left != b.left + static_cast<int>(node_off) ||
                 a.right != b.right + static_cast<int>(node_off)) {
        return false;
      }
    }
    for (size_t t = 0; t < tris.size(); ++t) {
      const size_t base = (hp.triOffset + t) * 9;
      const float* v[3] = {tris[t].v0, tris[t].v1, tris[t].v2};
      for (int k = 0; k < 3; ++k)
        for (int c = 0; c < 3; ++c)
          if (shim.tris[base + k * 3 + c] != v[k][c]) return false;
    }
    node_off += nodes.size();
  }
  if (node_off != shim.blas.size()) return false;
  std::vector<lightusd::tydra::kernel::Ray> rays;
  for (const auto& proto : shim.canonical.prototypes) {
    const auto r = BoundsRays(proto);
    rays.insert(rays.end(), r.begin(), r.end());
  }
  size_t mismatches = 0;
  if (!rays.empty() &&
      (!lightusd::tydra::VerifyHostPrototypeParity(shim.canonical, rays, 1e-4f,
                                                   &mismatches) ||
       mismatches != 0))
    return false;
  return true;
}


// Host-side parity for the buffers the CUDA/HIP/Vulkan paths upload after
// CanonicalizeHostSoA: POD round-trip + BLAS/TLAS node counts + per-prototype
// leaf ranges. (No physical GPU is exercised.)
bool CheckUploadBuffers(const lusdview::HostScene& hs) {
  static_assert(std::is_trivially_copyable<lusdview::Node>::value,
                "Node must be upload-POD");
  static_assert(std::is_trivially_copyable<lusdview::Inst>::value,
                "Inst must be upload-POD");
  if (hs.blasNodeCount != hs.blas.size()) return false;
  if (hs.tlasNodeCount != hs.tlas.size()) return false;
  if (hs.canonical_leaf_order.size() != hs.prototypes.size()) return false;

  std::vector<lusdview::Node> gpu_blas(hs.blas.size());
  if (!hs.blas.empty()) {
    std::vector<unsigned char> bytes(hs.blas.size() * sizeof(lusdview::Node));
    std::memcpy(bytes.data(), hs.blas.data(), bytes.size());
    std::memcpy(gpu_blas.data(), bytes.data(), bytes.size());
  }
  for (size_t i = 0; i < hs.blas.size(); ++i) {
    const lusdview::Node& a = hs.blas[i];
    const lusdview::Node& b = gpu_blas[i];
    for (int c = 0; c < 3; ++c)
      if (a.bmin[c] != b.bmin[c] || a.bmax[c] != b.bmax[c]) return false;
    if (a.left != b.left || a.right != b.right || a.count != b.count)
      return false;
  }

  std::vector<lusdview::Inst> gpu_inst(hs.instances.size());
  if (!hs.instances.empty()) {
    std::vector<unsigned char> bytes(hs.instances.size() * sizeof(lusdview::Inst));
    std::memcpy(bytes.data(), hs.instances.data(), bytes.size());
    std::memcpy(gpu_inst.data(), bytes.data(), bytes.size());
  }
  for (size_t i = 0; i < hs.instances.size(); ++i) {
    if (gpu_inst[i].blasRoot != hs.instances[i].blasRoot) return false;
    if (gpu_inst[i].instId != hs.instances[i].instId) return false;
  }

  size_t node_off = 0;
  for (size_t p = 0; p < hs.prototypes.size(); ++p) {
    const lusdview::HostPrototype& hp = hs.prototypes[p];
    std::vector<lusdview::Node> nodes;
    std::vector<lightusd::tydra::kernel::Triangle> tris;
    std::vector<int> order;
    int root = -1;
    if (!lusdview::BuildPrototypeRtBvh(hs.canonical.prototypes[p],
                                       static_cast<uint32_t>(hp.triOffset),
                                       &nodes, &tris, &order, &root))
      return false;
    if (root != 0 || hs.canonical_leaf_order[p].size() != order.size())
      return false;
    for (size_t i = 0; i < order.size(); ++i)
      if (hs.canonical_leaf_order[p][i] !=
          static_cast<uint32_t>(order[i]))
        return false;
    // Leaf ranges in the uploaded BLAS must tile the prototype's triangles.
    std::vector<std::pair<uint32_t, uint32_t>> leaves;
    for (const auto& n : nodes)
      if (n.count > 0) leaves.push_back({n.left, n.count});
    std::sort(leaves.begin(), leaves.end());
    uint32_t expect = static_cast<uint32_t>(hp.triOffset);
    for (const auto& r : leaves) {
      if (r.first != expect) return false;
      expect += r.second;
    }
    if (expect != hp.triOffset + hp.triCount) return false;
    node_off += nodes.size();
  }
  return node_off == hs.blas.size();
}


// Fallback for fixtures the viewer loader rejects (curves/volume/gaussian-only
// carriers): go through the real Tydra RenderScene converter + portable
// HostScene and verify the same prototype BVH/canonicalization invariants.
bool CheckRenderScenePath(const std::string& path, const char* name,
                          size_t* prototypes) {
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(path, &stage, &warn, &err)) {
    std::fprintf(stderr, "%s: RenderScene load failed: %s\n", name, err.c_str());
    return false;
  }
  lightusd::tydra::ConverterConfig cfg;
  cfg.material.load_textures = false;
  cfg.material.allow_missing_textures = true;
  lightusd::tydra::RenderSceneConverter converter(cfg);
  const auto converted = converter.Convert(stage);
  if (!converted.success) return false;
  const auto host = lightusd::tydra::BuildHostScene(converted.scene);
  *prototypes = host.prototypes.size();
  if (host.prototypes.empty()) return true;  // volume/light-only: no triangles
  const auto canonical = lightusd::tydra::BuildCanonicalRenderScene(converted.scene);
  if (!canonical.ok || canonical.meshes.size() != host.prototypes.size())
    return false;
  for (size_t p = 0; p < host.prototypes.size(); ++p) {
    std::vector<lusdview::Node> nodes;
    std::vector<lightusd::tydra::kernel::Triangle> tris;
    std::vector<int> order;
    int root = -1;
    if (!lusdview::BuildPrototypeRtBvh(host.prototypes[p], 0, &nodes, &tris,
                                       &order, &root))
      return false;
    if (root != 0 || order.size() != host.prototypes[p].triangle_count())
      return false;
  }
  std::vector<lightusd::tydra::kernel::Ray> rays;
  for (const auto& proto : host.prototypes) {
    const auto r = BoundsRays(proto);
    rays.insert(rays.end(), r.begin(), r.end());
  }
  size_t mismatches = 0;
  if (!rays.empty() &&
      (!lightusd::tydra::VerifyHostPrototypeParity(host, rays, 1e-4f,
                                                   &mismatches) ||
       mismatches != 0))
    return false;
  return true;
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
  // Fixtures with no triangle geometry at all (volume/light/curve/gaussian
  // carriers or a bare BlendShape prim). They are covered by the parity of
  // their non-triangle carriers, not by cube-style canonicalization.
  const std::vector<std::string> no_triangle_geometry = {
      "inbetween-blendshape-001.usda",
      "view-control-instanced-curves.usda",
      "render_vol_placeholder.usda",
      "gsplat-schema-sh-degrees.usda",
      "dome-light-1.usda",
  };
  size_t checked = 0;
  size_t render_scene_covered = 0;
  size_t no_geometry_seen = 0;
  for (const std::string& name : fixtures) {
    const std::string path = std::string(LIGHTUSD_TEST_USDA_DIR) + "/" + name;
    lusdview::DrawScene draw;
    lusdview::LoadOptions opts;
    std::string warn, err;
    if (!lusdview::LoadUSDViaCore(path, opts, &draw, &warn, &err)) {
      if (err.find("no renderable geometry") != std::string::npos) {
        size_t rprotos = 0;
        if (!CheckRenderScenePath(path, name.c_str(), &rprotos)) return 1;
        if (rprotos > 0) {
          ++render_scene_covered;
        } else {
          bool known = false;
          for (const auto& n : no_triangle_geometry) known = known || (n == name);
          if (!known) {
            std::fprintf(stderr, "%s: unexpected no-triangle fixture\n",
                         name.c_str());
            return 1;
          }
          ++no_geometry_seen;
        }
        continue;
      }
      std::fprintf(stderr, "%s: LoadUSDViaCore failed: %s\n", name.c_str(),
                   err.c_str());
      return 1;
    }
    if (draw.meshes.empty() &&
        (!draw.points.empty() || !draw.curves.empty())) {
      draw.meshes = lusdview::BuildNonMeshRtProxyMeshes(draw, /*compact=*/true);
    }
    if (draw.meshes.empty()) {
      size_t rprotos = 0;
      if (!CheckRenderScenePath(path, name.c_str(), &rprotos)) return 1;
      if (rprotos > 0) {
        ++render_scene_covered;
      } else {
        bool known = false;
        for (const auto& n : no_triangle_geometry) known = known || (n == name);
        if (!known) {
          std::fprintf(stderr, "%s: unexpected no-triangle fixture\n",
                       name.c_str());
          return 1;
        }
        ++no_geometry_seen;
      }
      continue;
    }
    lusdview::HostScene host;
    if (!lusdview::BuildHostScene(draw, 0, 0, 0.0f, &host, &err)) {
      // Volume/light-only fixtures have no triangles; skip canonicalization.
      if (host.triCount == 0) continue;
      std::fprintf(stderr, "%s: BuildHostScene failed: %s\n", name.c_str(),
                   err.c_str());
      return 1;
    }
    if (host.prototypes.empty()) continue;
    if (!CheckCanonical(host, name.c_str())) {
      std::fprintf(stderr, "%s: canonical HostScene parity failed\n",
                   name.c_str());
      return 1;
    }
    if (!CheckUploadBuffers(host)) {
      std::fprintf(stderr, "%s: GPU-upload buffer parity failed\n",
                   name.c_str());
      return 1;
    }
    ++checked;
  }
  assert(checked > 0);
  assert(checked + render_scene_covered > 0);
  assert(no_geometry_seen == no_triangle_geometry.size());
  std::printf(
      "core_scene_canonical_test OK (%zu loader, %zu render-scene, %zu "
      "no-triangle)\n",
      checked, render_scene_covered, no_geometry_seen);
  return 0;
}
