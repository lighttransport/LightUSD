# mayaio: Maya ASCII / Maya Binary reader (C11)

A small, dependency-free reader for Autodesk Maya scene files, written in
C11 against libc only (`<math.h>` for the transform helper). It does not
depend on LightUSD; copy `maya.h` and the four `maya-*.c` files into another
project and compile them with any C11 compiler:

```sh
cc -std=c11 -O2 -c maya-scene.c maya-ascii.c maya-binary.c maya-mesh.c
```

Format entry point: Library of Congress, *Maya Scene File Format*
(<https://www.loc.gov/preservation/digital/formats/fdd/fdd000605.shtml>),
which points to Autodesk's descriptions of Maya ASCII (a MEL script) and
Maya Binary (an IFF-style chunk file).

## API

```c
#include "maya.h"

maya_options o = {0};
o.max_memory = 256u << 20;               /* optional budget */
char err[256];
maya_scene* s = maya_load_memory(bytes, size, &o, err, sizeof err);
for (size_t i = 0; i < s->node_count; ++i) {
  const maya_node* n = &s->nodes[i];      /* type, name, DAG parent, attrs */
  if (strcmp(n->type, "mesh") == 0) {
    maya_mesh m;
    if (maya_mesh_decode(s, n, &m, err, sizeof err) == 0) {
      /* m.points, m.face_counts, m.face_indices, m.uv_sets, creases ... */
      maya_mesh_free(&m);
    }
  }
}
maya_scene_free(s);
```

The scene is a generic dependency graph: nodes (type, name, DAG parent,
attributes) and connections (`"node.attr" -> "node.attr"`, resolved to node
indices). Attributes keep their Maya short names (`t`, `r`, `vt`, `fc`, ...)
without the trailing index range: `.vt[0:165]` and `.vt[166:171]` are merged
into one array `vt` with `elem` = 3. Values are numbers (as `double`),
strings, or raw bytes (binary-only mesh/component chunks).

Helpers:

- `maya_mesh_decode`: polygon meshes (points with `.pt` tweaks, faces from
  edge loops, UV sets with per-face-vertex indices, edge/vertex creases,
  smooth-mesh-preview flag) from either encoding.
- `maya_transform_matrix`: a transform/joint's local matrix from `t r s sh
  rp rpt sp spt ra ro jo` in Maya's order.
- `maya_component_ranges`: component lists (`"f[0:5]"`, binary `CMP#`).
- `maya_find_node`: name or DAG path (`a|b|c`) lookup.
- `maya_meters_per_unit`, `maya_degrees_per_angle_unit`: file units.

## Supported subset

**Maya ASCII**: `createNode` (`-n -p -s`), `setAttr` (flags, `-type`
numeric/vector/array types, `string`, `stringArray`, `componentList`,
`polyFaces` including continuation chunks, `dataPolyComponent`, booleans),
`connectAttr`, `parent` (incl. `-add` instancing), `select -ne` (attributes
of default nodes), `currentUnit`, `requires maya`. Other MEL is skipped up to
its `;`. File references (`file -r`) are reported, not loaded.

**Maya Binary** (`FOR4`/`FOR8`): `HEAD` (version), node forms with `CREA`
(name, parent) and attribute chunks `DBLE DBL2 DBL3 DBL4 FLT2 FLT3 FLT4
STR  MESH CMP#`, `SLCT` forms, and the `CONS` connection list (`CWFL`).
Values are big-endian; linear values are centimeters and angles radians
(Maya's internal units). Node types come from the form tag (`XFRM`
transform, `DMSH` mesh, `SHAD` shadingEngine, ...; plugin nodes carry a
numeric id, e.g. `0x0010A85E` mia_material_x); unknown tags are kept as
`tag:XXXX` / `plugin:0x...`.

The binary `MESH` chunk layout (vertices, edges with hard flags, face edge
loops, UV sets with per-face-vertex indices, edge creases) is documented in
`maya-mesh.c`. It was established against `.ma`/`.mb` exports of the same
scenes (Maya 2015 / 2018); face holes in binary meshes are not decoded.

Not supported: compressed/encrypted files, construction history evaluation
(meshes are read from their stored geometry), animation curves, NURBS,
expressions and MEL execution.

## Robustness

Every size, offset, count and index is checked before use, allocations are
charged to `max_memory`, the chunk tree is walked with explicit loops (no
recursion), and malformed input fails with a message. `tests/maya/fuzz_maya.c`
is a libFuzzer harness (ASan/UBSan).

License: Apache-2.0.
