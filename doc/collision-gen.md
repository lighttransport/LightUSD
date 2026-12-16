# usd-collision-gen: convex decomposition of mesh colliders

```
usd-collision-gen robot.usda -o collision.usda [--concavity 0.02] [--max-parts 16] [--include-hull] [--json]
```

A single convex hull fills every concavity of a mesh. For each `PhysicsCollisionAPI` Mesh (default: those with no
`physics:approximation`, `none` or `convexDecomposition`; `--include-hull` adds `convexHull` ones) the tool cuts the mesh
with axis-aligned planes until each part's convex hull hugs the part's own surface, and writes an override layer to
sublayer over the asset.

- **Several parts:** the original gets `physics:collisionEnabled = false` and one `convex_part_N` child Mesh per part
  (`PhysicsCollisionAPI`, `convexHull`, purpose `guide`), points stored inline in the layer, in the mesh's local space.
- **Already convex:** the mesh just gets `physics:approximation = "convexHull"`.

Measure: concavity = largest distance from a part's hull surface to the part's own surface (exact point to triangle
distance), divided by the whole mesh's bounding-box diagonal. Hull faces lying on a cut plane are ignored since they are
the cut and not the shape. The worst part is split first at the median of its triangles along its longest axis, until all
parts are under `--concavity` or `--max-parts` is reached. Parts overlap by design.

Robustness (checked by `tests/collision-gen-corpus.py` on 117 MuJoCo Menagerie meshes: every sampled surface point is
inside a part, every part compiles in MuJoCo, concavity never gets worse; median time 0.05 s, worst 2 s):

- Hulls are built from a bounded set of extreme points (dense meshes otherwise cost minutes) and grown slightly when
  that set cannot reach the tolerance.
- A split is accepted only when both halves have a real volume (at least 1e-5 of the whole hull) and neither is more
  concave than the parent, so flat or sliver pieces are never emitted and no surface is dropped.

Notes: parts overlap, so author `physics:mass` on the body rather than deriving it from the parts (`usd-mass-props`
would double count the overlap). The method is geometric and not as tight as V-HACD for organic shapes, but it is
dependency free, deterministic and fast. Tested in `tests/core/test_collision_decompose.cc` (convex mesh stays whole,
dumbbell and L shape split, a dense dented sphere far from the origin stays covered without slivers, the override layer
composes).

## Instancing

Meshes below a native instance are reported and skipped: OpenUSD ignores opinions authored there.
