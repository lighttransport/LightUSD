// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "lightusd-c.h"
#include "lightusd-render-c.h"

static const char kSource[] =
    "#usda 1.0\n"
    "def Mesh \"M\" {\n"
    "  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]\n"
    "  int[] faceVertexCounts = [3]\n"
    "  int[] faceVertexIndices = [0,1,2]\n"
    "  float3[] extent = [(0,0,0),(1,1,0)]\n"
    "}\n";

int main(void) {
  lightusd_stage* stage = NULL;
  assert(lightusd_stage_load_from_memory((const uint8_t*)kSource,
                                         sizeof(kSource) - 1, NULL,
                                         &stage) == LIGHTUSD_OK);
  lightusd_render_config cfg;
  lightusd_render_config_init(&cfg);
  lightusd_render_scene* scene = NULL;
  assert(lightusd_render_convert(stage, &cfg, &scene) == LIGHTUSD_OK);
  assert(scene != NULL);

  lightusd_render_validation v = {0};
  v.struct_size = sizeof(v);
  assert(lightusd_render_scene_validate(scene, &v) == LIGHTUSD_OK);
  assert(v.valid == 1);
  assert(v.issue_count == 0);

  const int32_t mesh_id = lightusd_render_lookup(scene, LIGHTUSD_RENDER_MESH, "/M");
  assert(mesh_id >= 0);
  lightusd_render_validation mv = {0};
  mv.struct_size = sizeof(mv);
  assert(lightusd_render_mesh_validate(scene, mesh_id, &mv) == LIGHTUSD_OK);
  assert(mv.valid == 1 && mv.issue_count == 0);

  assert(lightusd_render_mesh_validate(scene, 99, &mv) == LIGHTUSD_ERR_NOT_FOUND);
  assert(lightusd_render_scene_validate(NULL, &v) == LIGHTUSD_ERR_INVALID_ARG);

  lightusd_render_scene_destroy(scene);
  lightusd_stage_destroy(stage);
  return 0;
}
