/* SPDX-License-Identifier: Apache-2.0
 * libFuzzer harness for the standalone mayaio reader (src/reader/maya):
 * parse, then decode every mesh, transform and component list. Standalone
 * (no LightUSD needed):
 *
 *   clang -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined \
 *     -Isrc/reader/maya tests/maya/fuzz_maya.c src/reader/maya/maya-*.c -lm -o fuzz_maya
 *   ./fuzz_maya -max_len=65536 corpus/ tests/maya/
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "maya.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  maya_options o;
  memset(&o, 0, sizeof(o));
  o.max_memory = 64u << 20;
  o.max_nodes = 100000;
  char err[256];
  maya_scene* s = maya_load_memory(data, size, &o, err, sizeof(err));
  if (!s) return 0;
  for (size_t i = 0; i < s->node_count; ++i) {
    const maya_node* n = &s->nodes[i];
    double m[16];
    maya_transform_matrix(s, n, m);
    char path[128];
    maya_node_path(s, (int32_t)i, path, sizeof(path));
    if (strcmp(n->type, "mesh") == 0) {
      maya_mesh mesh;
      if (maya_mesh_decode(s, n, &mesh, err, sizeof(err)) == 0) maya_mesh_free(&mesh);
    }
    for (size_t a = 0; a < n->attr_count; ++a) {
      int32_t* r = NULL;
      if (maya_component_ranges(&n->attrs[a], 'f', &r) >= 0) free(r);
    }
  }
  for (size_t i = 0; i < s->connection_count; ++i) (void)maya_find_node(s, s->connections[i].src);
  maya_scene_free(s);
  return 0;
}
