// SPDX-License-Identifier: Apache-2.0
// Real USD -> RenderScene -> Tydra HostScene -> BVH-vs-brute-force parity.
#include <cassert>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "load-usd.hh"
#include "tydra/render-converter.hh"
#include "tydra/raytracing/host-scene.hh"

using namespace lightusd::tydra;

int main() {
  lightusd::Stage stage;
  std::string warn, err;
  const std::string path = std::string(LIGHTUSD_TEST_USDA_DIR) + "/cube.usda";
  assert(lightusd::LoadUSDComposed(path, &stage, &warn, &err));

  RenderSceneConverter converter;
  ConvertResult result = converter.Convert(stage);
  assert(result.success);

  HostScene host = BuildHostScene(result.scene);
  assert(host.source_mesh_count > 0);
  assert(!host.triangles.empty());
  assert(host.bvh.valid);
  assert(host.triangle_count == host.triangles.size());
  assert(host.prototypes.size() == host.source_mesh_count);
  for (const auto& p : host.prototypes) {
    assert(p.triangle_count() > 0);
    assert(p.positions.size() == p.triangle_count() * 9);
    assert(p.bvh.nodes.size() > 0);
  }

  std::vector<kernel::Ray> rays;
  for (int y = -8; y <= 8; ++y) {
    for (int x = -8; x <= 8; ++x) {
      kernel::Ray ray;
      ray.origin[0] = x * 0.25f;
      ray.origin[1] = y * 0.25f;
      ray.origin[2] = -8.0f;
      ray.direction[0] = 0;
      ray.direction[1] = 0;
      ray.direction[2] = 1;
      rays.push_back(ray);
    }
  }
  size_t mismatches = 0;
  assert(VerifyHostSceneParity(host, rays, 1e-4f, &mismatches));
  assert(mismatches == 0);
  size_t prototype_mismatches = 0;
  assert(VerifyHostPrototypeParity(host, rays, 1e-4f, &prototype_mismatches));
  assert(prototype_mismatches == 0);

  // at least the center ray hits the cube
  kernel::Ray center;
  center.origin[0] = 0; center.origin[1] = 0; center.origin[2] = -8;
  center.direction[2] = 1;
  const kernel::RayHit h = kernel::RaycastBvh(host.triangles, host.bvh, center);
  assert(h.hit);
  std::cout << "center hit t=" << h.t << " tri=" << h.triangle_index << "\n";
  assert(h.t > 0.0f && h.t < 8.1f);

  std::cout << "test_host_scene_parity OK (" << host.triangles.size()
            << " triangles, " << rays.size() << " rays)\n";
  return 0;
}
