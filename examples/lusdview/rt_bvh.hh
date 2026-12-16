// SPDX-License-Identifier: Apache-2.0
// lusdview — shared CPU BVH builders for the CUDA/HIP screenshot ray tracers.
// `Node` must stay layout-compatible with the `Node` struct in the trace kernel
// (raytracer_kernel_src.txt): count>0 => leaf (left = first prim), count==0 =>
// interior (left/right = child node indices).
#pragma once

#include <vector>

namespace lusdview {

struct Node {
  float bmin[3];
  float bmax[3];
  int left;
  int right;
  int count;
};

// Median-split BVH over triangle centroids (per-prototype BLAS). Appends nodes to
// `nodes`, reorders `idx` so leaves reference contiguous ranges, returns the root
// node index. `tris` = 9 floats/triangle. Serial (prototypes are small).
int BuildBvh(std::vector<Node>& nodes, std::vector<int>& idx, int first, int count,
             const std::vector<float>& cent, const std::vector<float>& tris);

// Binned-SAH BVH with the same contract as BuildBvh (Node layout, root =
// first appended node, leaves of at most 4 triangles, `idx` reordered to
// leaf order). Iterative (explicit task stack). Fewer node visits per ray
// than the median split, which matters for short subsurface-walk rays.
int BuildBvhSah(std::vector<Node>& nodes, std::vector<int>& idx, int first, int count,
                const std::vector<float>& cent, const std::vector<float>& tris);

// Median-split BVH over instance WORLD-AABB centroids (the TLAS). `aabb` = 6
// floats/instance (lo.xyz, hi.xyz); `cent` = 3 floats/instance. Reorders `idx`
// to leaf order and returns the node vector with the root at index 0. Parallelized
// across the top levels (std::async) so it scales to tens of millions of
// instances; the result is identical to a serial median-split build.
std::vector<Node> BuildTlas(std::vector<int>& idx, int count,
                            const std::vector<float>& cent,
                            const std::vector<float>& aabb);

// Binned-SAH TLAS over instance world AABBs (`aabb` 6 floats/instance,
// `cent` 3), leaves of at most `maxLeaf` instances; same contract as
// BuildTlas (root at 0, idx reordered to leaf order). Serial.
std::vector<Node> BuildTlasSah(std::vector<int>& idx, int count,
                               const std::vector<float>& cent,
                               const std::vector<float>& aabb, int maxLeaf);

// Compact BVH2 node for the GPU traversal (as Cycles' BVH2): an interior
// node holds both children's boxes, so one 64-byte, float4-aligned read
// tests both children; leaves have no node of their own. Must match `WNode`
// in the trace kernel.
//   a = (L.min.x, L.max.x, L.min.y, L.max.y)
//   b = (R.min.x, R.max.x, R.min.y, R.max.y)
//   c = (L.min.z, L.max.z, R.min.z, R.max.z)
//   d = (left ref, right ref, 0, 0)
// A child ref >= 0 is an interior node index; a leaf is ~((first<<2)|(count-1))
// (leaves hold 1..4 primitives, first < 2^29).
struct WNode {
  float a[4];
  float b[4];
  float c[4];
  int d[4];
};
static_assert(sizeof(WNode) == 64, "WNode must stay 64 bytes");

// Appends the tree rooted at `root` of `nodes` to `out` in preorder (a left
// child follows its parent) and returns the root's index in `out`, or -1 when
// a leaf can't be encoded. A leaf root becomes one node whose two children
// are that leaf. The children's boxes are copied bit for bit, so traversal
// tests the same boxes in the same order as on `nodes`.
int AppendWideBvh(const std::vector<Node>& nodes, int root, std::vector<WNode>* out);

}  // namespace lusdview
