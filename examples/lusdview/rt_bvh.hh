// SPDX-License-Identifier: Apache-2.0
// lusdview — shared CPU BVH builders for the CUDA/HIP screenshot ray tracers.
// `Node` must stay layout-compatible with the `Node` struct in the trace kernel
// (raytracer_kernel_src.txt): count>0 => leaf (left = first prim), count==0 =>
// interior (left/right = child node indices).
#pragma once

#include <cstdint>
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

// AMD RDNA2+ hardware box node (image_bvh64_intersect_ray, "box32", 128 B):
// four child codes, then each child's box (min xyz, max xyz). The hardware
// returns the codes of the children the ray enters before tmax, nearest
// first, and 0xffffffff for the rest; it never reads the codes. Here a code
// is an interior node index (< 2^31), or 0x80000000 | (first<<2) | (count-1)
// for a leaf of 1..4 triangles. An unused slot has code 0xffffffff and an
// inverted box.
struct HwBox4Node {
  uint32_t child[4];
  float box[4][6];
  uint32_t pad[4];
};
static_assert(sizeof(HwBox4Node) == 128, "HwBox4Node must stay 128 bytes");
constexpr uint32_t kHwBox4Leaf = 0x80000000u;
constexpr uint32_t kHwBox4None = 0xffffffffu;

// Appends a 4-wide copy of the compact BVH2 tree rooted at `root` of `wide`
// to `out` (each node takes its BVH2 node's two children and opens the
// largest interior ones until it has four) and returns the root's index in
// `out`, or -1 when a leaf can't be encoded. Boxes are grown by a few ulps,
// so the hardware's box test never rejects a child the software test enters.
int AppendHwBox4(const std::vector<WNode>& wide, int root, std::vector<HwBox4Node>* out);

// AMD RDNA4 (gfx12) BVH8 nodes for image_bvh8_intersect_ray, 128 B each, in
// the layout Mesa RADV documents (src/amd/vulkan/bvh/README.md, MIT):
// box nodes with up to eight quantized children, and compressed primitive
// nodes holding up to eight triangle pairs (shared, prefix-compressed
// vertices; the global triangle index as primitive id). A node's id is
// (index * 128) >> 3, plus type 5 for box nodes; a primitive child's id adds
// its pair index in the node instead ((p & 3) | (p >= 4 ? 8 : 0)).
struct HwBvh8Node {
  uint32_t w[32];
};
static_assert(sizeof(HwBvh8Node) == 128, "HwBvh8Node must stay 128 bytes");
constexpr uint32_t kHwBvh8Box = 5u;
inline uint32_t HwBvh8Id(int index, uint32_t type) { return uint32_t(index) * 16u | type; }

// Appends a BVH8 copy of the compact BVH2 tree rooted at `root` of `wide`
// (triangles `tris`, 9 floats each) to `out` and returns the root box node's
// index in `out`, or -1 when it can't be encoded (a triangle index past 2^28,
// or more than 2^28 nodes). Each box node opens its BVH2 children, largest
// interior first, until eight child slots are used; a leaf takes one slot
// per triangle pair, and a node's pairs share as few primitive nodes as fit. Child boxes are grown by a few ulps before quantizing,
// so the hardware never rejects a child the software box test enters.
int AppendHwBvh8(const std::vector<WNode>& wide, int root, const float* tris,
                 std::vector<HwBvh8Node>* out);

// RDNA4 BVH8 top level: box nodes over instance nodes (type 6, two 128-byte
// nodes each). An instance node holds the world-to-object matrix, the
// instance's index as 24-bit user data, and one child box covering its
// BLAS in object space; the hardware transforms the ray into object space
// when it reaches one and returns that ray, so the walk continues in the
// instance's BLAS (its root id is kept on the side, `luHwRoots`).
constexpr uint32_t kHwBvh8Instance = 6u;
struct HwBvh8Instance {
  float w2o[12];      // world->object, row-major 3x4
  float objBox[6];    // the BLAS bounds in object space (min xyz, max xyz)
  float worldBox[6];  // the instance's bounds in world space
};

// Appends the top level for the compact TLAS rooted at `root` of `wide`
// (leaves index `inst`) to `out` and returns its root box node's index, or
// -1 when it can't be encoded (more than 2^24 instances).
int AppendHwTlas8(const std::vector<WNode>& wide, int root,
                  const std::vector<HwBvh8Instance>& inst, std::vector<HwBvh8Node>* out);

// Object- and world-space bounds of every instance, from its BLAS root's
// two child boxes in `wideBlas` and its transforms.
void HwBvh8InstanceBounds(const std::vector<WNode>& wideBlas, int blasRoot, const float w2o[12],
                          const float o2w[12], HwBvh8Instance* out);

}  // namespace lusdview
