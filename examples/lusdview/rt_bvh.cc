// SPDX-License-Identifier: Apache-2.0
// lusdview — shared CPU BVH builders (see rt_bvh.hh).
#include "rt_bvh.hh"

#include <cmath>
#include <cstring>

#include <algorithm>
#include <future>

namespace lusdview {

int BuildBvh(std::vector<Node>& nodes, std::vector<int>& idx, int first, int count,
             const std::vector<float>& cent, const std::vector<float>& tris) {
  int self = static_cast<int>(nodes.size());
  nodes.push_back({});
  Node nd{};
  float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i) {
    const float* tv = &tris[idx[first + i] * 9];
    for (int v = 0; v < 3; ++v)
      for (int k = 0; k < 3; ++k) {
        bmin[k] = std::min(bmin[k], tv[v * 3 + k]);
        bmax[k] = std::max(bmax[k], tv[v * 3 + k]);
      }
  }
  for (int k = 0; k < 3; ++k) { nd.bmin[k] = bmin[k]; nd.bmax[k] = bmax[k]; }
  if (count <= 4) {
    nd.left = first; nd.right = 0; nd.count = count;
    nodes[self] = nd;
    return self;
  }
  float cmin[3] = {1e30f, 1e30f, 1e30f}, cmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i)
    for (int k = 0; k < 3; ++k) {
      float c = cent[idx[first + i] * 3 + k];
      cmin[k] = std::min(cmin[k], c);
      cmax[k] = std::max(cmax[k], c);
    }
  int axis = 0;
  if (cmax[1] - cmin[1] > cmax[axis] - cmin[axis]) axis = 1;
  if (cmax[2] - cmin[2] > cmax[axis] - cmin[axis]) axis = 2;
  int mid = first + count / 2;
  std::nth_element(idx.begin() + first, idx.begin() + mid, idx.begin() + first + count,
                   [&](int a, int b) { return cent[a * 3 + axis] < cent[b * 3 + axis]; });
  int left = BuildBvh(nodes, idx, first, count / 2, cent, tris);
  int right = BuildBvh(nodes, idx, mid, count - count / 2, cent, tris);
  nd.left = left; nd.right = right; nd.count = 0;
  nodes[self] = nd;
  return self;
}

namespace {

struct Box {
  float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
  void grow(const Box& b) {
    for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], b.lo[k]); hi[k] = std::max(hi[k], b.hi[k]); }
  }
  float area() const {
    if (lo[0] > hi[0]) return 0.0f;
    const float dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    return 2.0f * (dx * dy + dy * dz + dz * dx);
  }
};

// Binned SAH over `cent` (3 floats per primitive) with primitive boxes from
// `primBox(i)`; leaves of at most `maxLeaf` primitives. Appends nodes, root
// first, and reorders idx[first, first+count) to leaf order.
template <class PrimBox>
int BuildSah(std::vector<Node>& nodes, std::vector<int>& idx, int first, int count,
             const std::vector<float>& cent, PrimBox primBox, int maxLeaf) {
  constexpr int kBins = 16;
  struct Task { int node, first, count; };
  const int root = static_cast<int>(nodes.size());
  nodes.push_back({});
  std::vector<Task> stack{{root, first, count}};
  while (!stack.empty()) {
    const Task t = stack.back();
    stack.pop_back();
    Box bounds, cbounds;
    for (int i = 0; i < t.count; ++i) {
      const int tri = idx[t.first + i];
      bounds.grow(primBox(tri));
      for (int k = 0; k < 3; ++k) {
        const float c = cent[size_t(tri) * 3 + k];
        cbounds.lo[k] = std::min(cbounds.lo[k], c);
        cbounds.hi[k] = std::max(cbounds.hi[k], c);
      }
    }
    Node nd{};
    for (int k = 0; k < 3; ++k) { nd.bmin[k] = bounds.lo[k]; nd.bmax[k] = bounds.hi[k]; }
    if (t.count <= maxLeaf) {
      nd.left = t.first; nd.right = 0; nd.count = t.count;
      nodes[size_t(t.node)] = nd;
      continue;
    }
    // Binned SAH over centroid bounds; cost = nL * A(L) + nR * A(R).
    int bestAxis = -1, bestSplit = 0;
    float bestCost = 1e38f;
    for (int axis = 0; axis < 3; ++axis) {
      const float ext = cbounds.hi[axis] - cbounds.lo[axis];
      if (!(ext > 0.0f)) continue;
      const float scale = float(kBins) / ext;
      Box bin[kBins];
      int cnt[kBins] = {};
      for (int i = 0; i < t.count; ++i) {
        const int tri = idx[t.first + i];
        int b = int((cent[size_t(tri) * 3 + axis] - cbounds.lo[axis]) * scale);
        b = std::min(std::max(b, 0), kBins - 1);
        ++cnt[b];
        bin[b].grow(primBox(tri));
      }
      float rightArea[kBins];
      int rightCount[kBins];
      Box acc;
      int n = 0;
      for (int b = kBins - 1; b > 0; --b) {
        acc.grow(bin[b]); n += cnt[b];
        rightArea[b] = acc.area(); rightCount[b] = n;
      }
      Box lacc;
      int ln = 0;
      for (int b = 0; b < kBins - 1; ++b) {
        lacc.grow(bin[b]); ln += cnt[b];
        if (ln == 0 || rightCount[b + 1] == 0) continue;
        const float cost = float(ln) * lacc.area() + float(rightCount[b + 1]) * rightArea[b + 1];
        if (cost < bestCost) { bestCost = cost; bestAxis = axis; bestSplit = b; }
      }
    }
    int mid;
    if (bestAxis >= 0) {
      const float scale = float(kBins) / (cbounds.hi[bestAxis] - cbounds.lo[bestAxis]);
      const float lo = cbounds.lo[bestAxis];
      auto it = std::partition(idx.begin() + t.first, idx.begin() + t.first + t.count, [&](int tri) {
        int b = int((cent[size_t(tri) * 3 + bestAxis] - lo) * scale);
        return std::min(std::max(b, 0), kBins - 1) <= bestSplit;
      });
      mid = static_cast<int>(it - idx.begin());
    } else {
      mid = t.first;  // all centroids coincide
    }
    if (mid <= t.first || mid >= t.first + t.count) {  // degenerate: median split
      int axis = 0;
      for (int k = 1; k < 3; ++k)
        if (cbounds.hi[k] - cbounds.lo[k] > cbounds.hi[axis] - cbounds.lo[axis]) axis = k;
      mid = t.first + t.count / 2;
      std::nth_element(idx.begin() + t.first, idx.begin() + mid, idx.begin() + t.first + t.count,
                       [&](int a, int b) { return cent[size_t(a) * 3 + axis] < cent[size_t(b) * 3 + axis]; });
    }
    const int left = static_cast<int>(nodes.size());
    nodes.push_back({});
    nodes.push_back({});
    nd.left = left; nd.right = left + 1; nd.count = 0;
    nodes[size_t(t.node)] = nd;
    stack.push_back({left + 1, mid, t.first + t.count - mid});
    stack.push_back({left, t.first, mid - t.first});
  }
  return root;
}

}  // namespace

int BuildBvhSah(std::vector<Node>& nodes, std::vector<int>& idx, int first, int count,
                const std::vector<float>& cent, const std::vector<float>& tris) {
  auto triBox = [&](int t) {
    Box b;
    const float* tv = &tris[size_t(t) * 9];
    for (int v = 0; v < 3; ++v)
      for (int k = 0; k < 3; ++k) {
        b.lo[k] = std::min(b.lo[k], tv[v * 3 + k]);
        b.hi[k] = std::max(b.hi[k], tv[v * 3 + k]);
      }
    return b;
  };
  return BuildSah(nodes, idx, first, count, cent, triBox, 4);
}

std::vector<Node> BuildTlasSah(std::vector<int>& idx, int count, const std::vector<float>& cent,
                               const std::vector<float>& aabb, int maxLeaf) {
  std::vector<Node> nodes;
  if (count <= 0) return nodes;
  nodes.reserve(size_t(count) * 2);
  auto instBox = [&](int i) {
    Box b;
    for (int k = 0; k < 3; ++k) { b.lo[k] = aabb[size_t(i) * 6 + k]; b.hi[k] = aabb[size_t(i) * 6 + 3 + k]; }
    return b;
  };
  BuildSah(nodes, idx, 0, count, cent, instBox, maxLeaf);
  return nodes;
}

namespace {

// Serial in-place TLAS builder over instance world-AABB centroids; appends to
// `nodes`, returns the root index. (The original median-split build.)
int BuildTlasSerial(std::vector<Node>& nodes, std::vector<int>& idx, int first,
                    int count, const std::vector<float>& cent,
                    const std::vector<float>& aabb) {
  int self = static_cast<int>(nodes.size());
  nodes.push_back({});
  Node nd{};
  float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i) {
    const float* a = &aabb[idx[first + i] * 6];
    for (int k = 0; k < 3; ++k) {
      bmin[k] = std::min(bmin[k], a[k]);
      bmax[k] = std::max(bmax[k], a[3 + k]);
    }
  }
  for (int k = 0; k < 3; ++k) { nd.bmin[k] = bmin[k]; nd.bmax[k] = bmax[k]; }
  if (count <= 4) {
    nd.left = first; nd.right = 0; nd.count = count;
    nodes[self] = nd;
    return self;
  }
  float cmin[3] = {1e30f, 1e30f, 1e30f}, cmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i)
    for (int k = 0; k < 3; ++k) {
      float c = cent[idx[first + i] * 3 + k];
      cmin[k] = std::min(cmin[k], c);
      cmax[k] = std::max(cmax[k], c);
    }
  int axis = 0;
  if (cmax[1] - cmin[1] > cmax[axis] - cmin[axis]) axis = 1;
  if (cmax[2] - cmin[2] > cmax[axis] - cmin[axis]) axis = 2;
  int mid = first + count / 2;
  std::nth_element(idx.begin() + first, idx.begin() + mid, idx.begin() + first + count,
                   [&](int a, int b) { return cent[a * 3 + axis] < cent[b * 3 + axis]; });
  int left = BuildTlasSerial(nodes, idx, first, count / 2, cent, aabb);
  int right = BuildTlasSerial(nodes, idx, mid, count - count / 2, cent, aabb);
  nd.left = left; nd.right = right; nd.count = 0;
  nodes[self] = nd;
  return self;
}

// Compute an interior node's bbox (over a leaf-order range) without building.
Node RangeNode(const std::vector<int>& idx, int first, int count,
               const std::vector<float>& aabb) {
  Node nd{};
  float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i) {
    const float* a = &aabb[idx[first + i] * 6];
    for (int k = 0; k < 3; ++k) {
      bmin[k] = std::min(bmin[k], a[k]);
      bmax[k] = std::max(bmax[k], a[3 + k]);
    }
  }
  for (int k = 0; k < 3; ++k) { nd.bmin[k] = bmin[k]; nd.bmax[k] = bmax[k]; }
  return nd;
}

constexpr int kMaxParDepth = 4;          // up to ~2^4 subtree threads
constexpr int kParThreshold = 200000;    // only parallelize big subtrees

// Build the subtree for idx[first, first+count) into a fresh node vector with the
// root at index 0; interior child refs are local to the returned vector, leaves
// keep their absolute `first`. The top `kMaxParDepth` levels split the work
// across std::async threads; below the threshold it falls back to the in-place
// serial builder (so no per-level node copying for the bulk of the tree).
std::vector<Node> BuildTlasPar(std::vector<int>& idx, int first, int count,
                               const std::vector<float>& cent,
                               const std::vector<float>& aabb, int depth) {
  if (depth >= kMaxParDepth || count < kParThreshold || count <= 4) {
    std::vector<Node> nodes;
    nodes.reserve(static_cast<size_t>(count) * 2 + 1);
    BuildTlasSerial(nodes, idx, first, count, cent, aabb);
    return nodes;
  }
  Node nd = RangeNode(idx, first, count, aabb);
  float cmin[3] = {1e30f, 1e30f, 1e30f}, cmax[3] = {-1e30f, -1e30f, -1e30f};
  for (int i = 0; i < count; ++i)
    for (int k = 0; k < 3; ++k) {
      float c = cent[idx[first + i] * 3 + k];
      cmin[k] = std::min(cmin[k], c);
      cmax[k] = std::max(cmax[k], c);
    }
  int axis = 0;
  if (cmax[1] - cmin[1] > cmax[axis] - cmin[axis]) axis = 1;
  if (cmax[2] - cmin[2] > cmax[axis] - cmin[axis]) axis = 2;
  int mid = first + count / 2;
  std::nth_element(idx.begin() + first, idx.begin() + mid, idx.begin() + first + count,
                   [&](int a, int b) { return cent[a * 3 + axis] < cent[b * 3 + axis]; });

  // Left and right operate on disjoint idx subranges, so they run concurrently.
  auto fut = std::async(std::launch::async, [&idx, &cent, &aabb, first, count, depth] {
    return BuildTlasPar(idx, first, count / 2, cent, aabb, depth + 1);
  });
  std::vector<Node> R = BuildTlasPar(idx, mid, count - count / 2, cent, aabb, depth + 1);
  std::vector<Node> L = fut.get();

  std::vector<Node> out;
  out.reserve(1 + L.size() + R.size());
  const int loff = 1;
  const int roff = 1 + static_cast<int>(L.size());
  nd.left = loff;
  nd.right = roff;
  nd.count = 0;
  out.push_back(nd);
  for (Node n : L) {
    if (n.count == 0) { n.left += loff; n.right += loff; }
    out.push_back(n);
  }
  for (Node n : R) {
    if (n.count == 0) { n.left += roff; n.right += roff; }
    out.push_back(n);
  }
  return out;
}

}  // namespace

namespace {

void WideBoxes(const Node& l, const Node& r, WNode* w) {
  w->a[0] = l.bmin[0]; w->a[1] = l.bmax[0]; w->a[2] = l.bmin[1]; w->a[3] = l.bmax[1];
  w->b[0] = r.bmin[0]; w->b[1] = r.bmax[0]; w->b[2] = r.bmin[1]; w->b[3] = r.bmax[1];
  w->c[0] = l.bmin[2]; w->c[1] = l.bmax[2]; w->c[2] = r.bmin[2]; w->c[3] = r.bmax[2];
  w->d[2] = 0; w->d[3] = 0;
}

bool LeafEncodable(const Node& n) {
  return n.count >= 1 && n.count <= 4 && n.left >= 0 && n.left < (1 << 29);
}

}  // namespace

int AppendWideBvh(const std::vector<Node>& nodes, int root, std::vector<WNode>* out) {
  if (root < 0 || size_t(root) >= nodes.size()) return -1;
  const Node& rn = nodes[size_t(root)];
  if (rn.count > 0) {
    if (!LeafEncodable(rn)) return -1;
    WNode w;
    WideBoxes(rn, rn, &w);
    w.d[0] = w.d[1] = ~((rn.left << 2) | (rn.count - 1));
    out->push_back(w);
    return int(out->size() - 1);
  }
  struct Task { int node, parent, side; };
  std::vector<Task> st{{root, -1, 0}};
  const int first = int(out->size());
  while (!st.empty()) {
    const Task t = st.back();
    st.pop_back();
    const Node& n = nodes[size_t(t.node)];
    const int w = int(out->size());
    out->push_back(WNode{});
    if (t.parent >= 0) (*out)[size_t(t.parent)].d[t.side] = w;
    WNode& wn = (*out)[size_t(w)];
    WideBoxes(nodes[size_t(n.left)], nodes[size_t(n.right)], &wn);
    const int kids[2] = {n.left, n.right};
    for (int side = 1; side >= 0; --side) {  // right pushed first: left is next
      const Node& c = nodes[size_t(kids[side])];
      if (c.count > 0) {
        if (!LeafEncodable(c)) return -1;
        (*out)[size_t(w)].d[side] = ~((c.left << 2) | (c.count - 1));
      } else {
        st.push_back({kids[side], w, side});
      }
    }
  }
  return first;
}

namespace {

struct HwSlot {
  float box[6];  // min xyz, max xyz
  int ref;       // WNode ref: >= 0 interior, else ~((first<<2)|(count-1))
};

HwSlot WideSlot(const WNode& w, int side) {
  HwSlot s;
  const float* xy = side ? w.b : w.a;
  s.box[0] = xy[0]; s.box[3] = xy[1];
  s.box[1] = xy[2]; s.box[4] = xy[3];
  s.box[2] = w.c[side ? 2 : 0]; s.box[5] = w.c[side ? 3 : 1];
  s.ref = w.d[side];
  return s;
}

float HwSlotArea(const HwSlot& s) {
  const float x = s.box[3] - s.box[0], y = s.box[4] - s.box[1], z = s.box[5] - s.box[2];
  return x * y + y * z + z * x;
}

// Grow [lo, hi] outward by about 4 ulps of its largest magnitude.
void HwGrow(float* lo, float* hi) {
  const float e = (std::fabs(*lo) + std::fabs(*hi)) * (1.0f / 2097152.0f) + 1e-30f;
  *lo -= e;
  *hi += e;
}

}  // namespace

int AppendHwBox4(const std::vector<WNode>& wide, int root, std::vector<HwBox4Node>* out) {
  if (root < 0 || size_t(root) >= wide.size()) return -1;
  struct Task { int wnode, parent, slot; };
  std::vector<Task> st{{root, -1, 0}};
  const int first = int(out->size());
  while (!st.empty()) {
    const Task t = st.back();
    st.pop_back();
    const WNode& w = wide[size_t(t.wnode)];
    HwSlot slots[4];
    int n = 0;
    slots[n++] = WideSlot(w, 0);
    if (w.d[1] != w.d[0]) slots[n++] = WideSlot(w, 1);  // a leaf root repeats its leaf
    while (n < 4) {
      int open = -1;
      float best = -1.0f;
      for (int i = 0; i < n; ++i)
        if (slots[i].ref >= 0 && HwSlotArea(slots[i]) > best) {
          best = HwSlotArea(slots[i]);
          open = i;
        }
      if (open < 0) break;
      const WNode& c = wide[size_t(slots[open].ref)];
      slots[open] = WideSlot(c, 0);
      slots[n++] = WideSlot(c, 1);
    }
    const int h = int(out->size());
    out->push_back(HwBox4Node{});
    if (t.parent >= 0) (*out)[size_t(t.parent)].child[t.slot] = uint32_t(h);
    HwBox4Node& hn = (*out)[size_t(h)];
    for (int i = 0; i < 4; ++i) {
      if (i >= n) {
        hn.child[i] = kHwBox4None;
        for (int k = 0; k < 3; ++k) {
          hn.box[i][k] = 1.0f;
          hn.box[i][k + 3] = -1.0f;
        }
        continue;
      }
      for (int k = 0; k < 3; ++k) {
        hn.box[i][k] = slots[i].box[k];
        hn.box[i][k + 3] = slots[i].box[k + 3];
        HwGrow(&hn.box[i][k], &hn.box[i][k + 3]);
      }
      if (slots[i].ref >= 0) {
        st.push_back({slots[i].ref, h, i});
      } else {
        const uint32_t code = kHwBox4Leaf | uint32_t(~slots[i].ref);
        if (code == kHwBox4None) return -1;
        hn.child[i] = code;
      }
    }
  }
  return first;
}

namespace {

// Node encoding below follows Mesa RADV's GFX12 encoder
// (src/amd/vulkan/bvh/encode.h, MIT licence): its bit writer, box-child
// quantization and uncompressed single/pair triangle node.
struct Bvh8BitWriter {
  uint32_t* d;
  uint32_t off = 0, temp = 0, count = 0, total = 0;
  void Write(uint32_t data, uint32_t bits) {
    total += bits;
    if (count + bits >= 32) {
      temp |= data << count;
      d[off++] = temp;
      bits -= 32 - count;
      data = count == 0 ? 0 : (data >> (32 - count));
      temp = 0;
      count = 0;
    }
    if (bits) temp |= data << count;
    count += bits;
  }
  void SkipTo(uint32_t target) {
    if (target <= total + 32) {
      Write(0, target - total);
      return;
    }
    if (count > 0) {
      d[off] = temp;
      temp = 0;
    }
    count = target % 32;
    total = target;
    off = target / 32;
  }
  void Finish() {
    if (count > 0) d[off] = temp;
  }
};

uint32_t FloatBits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}

// Compressed primitive node (Mesa RADV encode_triangles_gfx12.comp): up to
// eight triangle pairs sharing one list of at most 15 vertices, each stored
// as a per-axis payload below a common prefix with shared trailing zero
// bits; triangle ids as a base plus low-bit payloads. Geometry ids are all
// 0 (no bits). Each pair keeps prim_range_stop, so a box child names one
// pair through its node pointer's pair index.
struct Bvh8Packed {
  int pairs = 0;
  int tri[8][2];             // tri[p][1] < 0: single triangle
  uint32_t vtx[15][3];       // unique vertex bit patterns
  int nv = 0;
  uint8_t vi[8][6];          // per pair: tri0 v0..v2, tri1 v0..v2
};

int Bvh8Msb(uint32_t x) { int n = -1; while (x) { ++n; x >>= 1; } return n; }

// Bits a packed node needs, or a value over 1024 when it can't be encoded.
uint32_t Bvh8PackedBits(const Bvh8Packed& pk, uint32_t* tzOut, uint32_t pb[3],
                        uint32_t* idBaseBits, uint32_t* idBits) {
  if (pk.nv > 15) return 2048;
  uint32_t nonzero = 0, mask[3] = {0, 0, 0};
  for (int i = 0; i < pk.nv; ++i)
    for (int k = 0; k < 3; ++k) {
      nonzero |= pk.vtx[i][k];
      mask[k] |= pk.vtx[0][k] ^ pk.vtx[i][k];
    }
  uint32_t tz = 0;
  while (tz < 31 && !((nonzero >> tz) & 1u)) ++tz;
  uint32_t bits = 52;
  for (int k = 0; k < 3; ++k) {
    const uint32_t m = uint32_t(Bvh8Msb(mask[k]) + 1);
    pb[k] = m > tz ? m - tz : 1;
    bits += (32 - tz - pb[k]) + uint32_t(pk.nv) * pb[k];
  }
  const uint32_t base = uint32_t(pk.tri[0][0]);
  uint32_t x = 0;
  for (int p = 0; p < pk.pairs; ++p)
    for (int j = 0; j < 2; ++j) x |= uint32_t(pk.tri[p][j] >= 0 ? pk.tri[p][j] : pk.tri[p][0]) ^ base;
  *idBaseBits = uint32_t(Bvh8Msb(base) + 1);
  *idBits = uint32_t(Bvh8Msb(x) + 1);
  bits += *idBaseBits + uint32_t(2 * pk.pairs - 1) * *idBits + 29u * uint32_t(pk.pairs);
  *tzOut = tz;
  return bits;
}

// Adds a pair to `pk` if the node still fits; returns false (unchanged) if not.
bool Bvh8PackAdd(const float* tris, int t0, int t1, Bvh8Packed* pk) {
  if (pk->pairs == 8) return false;
  Bvh8Packed n = *pk;
  const int p = n.pairs++;
  n.tri[p][0] = t0;
  n.tri[p][1] = t1;
  for (int j = 0; j < 6; ++j) n.vi[p][j] = 0;
  for (int j = 0; j < (t1 >= 0 ? 6 : 3); ++j) {
    const float* v = tris + size_t(j < 3 ? t0 : t1) * 9 + size_t(j % 3) * 3;
    uint32_t u[3];
    for (int k = 0; k < 3; ++k) u[k] = FloatBits(v[k]);
    int f = -1;
    for (int i = 0; i < n.nv && f < 0; ++i)
      if (n.vtx[i][0] == u[0] && n.vtx[i][1] == u[1] && n.vtx[i][2] == u[2]) f = i;
    if (f < 0) {
      if (n.nv == 15) return false;
      f = n.nv++;
      for (int k = 0; k < 3; ++k) n.vtx[f][k] = u[k];
    }
    n.vi[p][j] = uint8_t(f);
  }
  uint32_t tz, pb[3], ib, ip;
  if (Bvh8PackedBits(n, &tz, pb, &ib, &ip) > 1024) return false;
  *pk = n;
  return true;
}

void EncodeBvh8Packed(const Bvh8Packed& pk, HwBvh8Node* node) {
  std::memset(node, 0, sizeof(*node));
  uint32_t tz, pb[3], ib, ip;
  Bvh8PackedBits(pk, &tz, pb, &ib, &ip);
  uint32_t mid = 52;
  for (int k = 0; k < 3; ++k) mid += (32 - tz - pb[k]) + uint32_t(pk.nv) * pb[k];
  Bvh8BitWriter b;
  b.d = node->w;
  for (int k = 0; k < 3; ++k) b.Write(pb[k] - 1, 5);
  b.Write(tz, 5);
  b.Write(0, 4);  // geometry index base bits / 2
  b.Write(0, 4);  // geometry index bits / 2
  b.Write(uint32_t(pk.pairs - 1), 3);
  b.Write(0, 1);  // vertex type
  b.Write(ib, 5);
  b.Write(ip, 5);
  b.Write(mid, 10);
  for (int k = 0; k < 3; ++k) {
    const uint32_t baseBits = 32 - tz - pb[k];
    if (baseBits > 0) b.Write(pk.vtx[0][k] >> (tz + pb[k]), baseBits);
  }
  for (int i = 0; i < pk.nv; ++i)
    for (int k = 0; k < 3; ++k) {
      const uint32_t m = pb[k] >= 32 ? 0xffffffffu : ((1u << pb[k]) - 1u);
      b.Write((pk.vtx[i][k] >> tz) & m, pb[k]);
    }
  const uint32_t im = ip >= 32 ? 0xffffffffu : ((1u << ip) - 1u);
  if (ib) b.Write(uint32_t(pk.tri[0][0]), ib);
  for (int p = 0; p < pk.pairs; ++p) {
    const uint32_t t0 = uint32_t(pk.tri[p][0]);
    const uint32_t t1 = uint32_t(pk.tri[p][1] >= 0 ? pk.tri[p][1] : pk.tri[p][0]);
    if (ip) {
      if (p > 0) b.Write(t0 & im, ip);
      b.Write(t1 & im, ip);
    }
  }
  b.SkipTo(1024 - 29u * uint32_t(pk.pairs));
  for (int p = pk.pairs - 1; p >= 0; --p) {
    const bool two = pk.tri[p][1] >= 0;
    b.Write(1, 1);  // prim_range_stop
    b.Write(0, 1);  // tri1 double sided
    b.Write(two ? 1 : 0, 1);  // tri1 opaque
    b.Write(two ? pk.vi[p][3] : 0, 4);
    b.Write(two ? pk.vi[p][4] : 0, 4);
    b.Write(two ? pk.vi[p][5] : 0, 4);
    b.Write(0, 1);  // tri0 double sided
    b.Write(1, 1);  // tri0 opaque
    b.Write(pk.vi[p][0], 4);
    b.Write(pk.vi[p][1], 4);
    b.Write(pk.vi[p][2], 4);
  }
  b.Finish();
}

struct Bvh8Slot {
  float box[6];  // min xyz, max xyz
  int ref;       // interior WNode index, or -1 for a primitive pair
  int tri0, tri1;
};

void TriPairBox(const float* tris, int t0, int t1, float* box) {
  for (int k = 0; k < 3; ++k) {
    box[k] = INFINITY;
    box[k + 3] = -INFINITY;
  }
  const int ts[2] = {t0, t1};
  for (int j = 0; j < 2; ++j) {
    if (ts[j] < 0) continue;
    const float* v = tris + size_t(ts[j]) * 9;
    for (int i = 0; i < 3; ++i)
      for (int k = 0; k < 3; ++k) {
        box[k] = std::min(box[k], v[i * 3 + k]);
        box[k + 3] = std::max(box[k + 3], v[i * 3 + k]);
      }
  }
}

// The 12-bit child box encoding of `box` inside a node at `origin` with
// power-of-two `ext` per axis: min rounded down, max rounded up minus one.
void EncodeBvh8Child(const float* origin, const float* ext, const float* box, uint32_t type,
                     uint32_t size, uint32_t* c) {
  uint32_t q[6];
  for (int k = 0; k < 3; ++k) {
    const double lo = std::floor(double(box[k] - origin[k]) / double(ext[k]) * 4096.0);
    const double hi = std::ceil(double(box[k + 3] - origin[k]) / double(ext[k]) * 4096.0) - 1.0;
    q[k] = uint32_t(std::min(std::max(lo, 0.0), 4095.0));
    q[k + 3] = uint32_t(std::min(std::max(hi, 0.0), 4095.0));
  }
  c[0] = q[0] | (q[1] << 12);
  c[1] = q[2] | (q[3] << 12) | (0xffu << 24);  // cull mask
  c[2] = q[4] | (q[5] << 12) | (type << 24) | (size << 28);  // size: 128-B steps to the next child
}

}  // namespace

int AppendHwBvh8(const std::vector<WNode>& wide, int root, const float* tris,
                 std::vector<HwBvh8Node>* out) {
  if (root < 0 || size_t(root) >= wide.size() || !tris) return -1;
  const auto slotCost = [](const HwSlot& s) {
    return s.ref >= 0 ? 1 : ((int(uint32_t(~s.ref) & 3u) + 1) + 1) / 2;
  };
  struct Task { int wnode, node; };
  const int first = int(out->size());
  out->push_back(HwBvh8Node{});
  std::vector<Task> st{{root, first}};
  while (!st.empty()) {
    const Task t = st.back();
    st.pop_back();
    const WNode& w = wide[size_t(t.wnode)];
    HwSlot slots[8];
    int n = 0, used = 0;
    slots[n++] = WideSlot(w, 0);
    used += slotCost(slots[0]);
    if (w.d[1] != w.d[0]) {  // a leaf root repeats its leaf
      slots[n++] = WideSlot(w, 1);
      used += slotCost(slots[1]);
    }
    for (;;) {
      int open = -1;
      float best = -1.0f;
      for (int i = 0; i < n; ++i) {
        if (slots[i].ref < 0) continue;
        const WNode& c = wide[size_t(slots[i].ref)];
        const int grow = slotCost(WideSlot(c, 0)) + slotCost(WideSlot(c, 1)) - 1;
        if (used + grow <= 8 && HwSlotArea(slots[i]) > best) {
          best = HwSlotArea(slots[i]);
          open = i;
        }
      }
      if (open < 0) break;
      const WNode& c = wide[size_t(slots[open].ref)];
      used += slotCost(WideSlot(c, 0)) + slotCost(WideSlot(c, 1)) - 1;
      slots[open] = WideSlot(c, 0);
      slots[n++] = WideSlot(c, 1);
    }
    // Interior children first, then one primitive child per triangle pair.
    Bvh8Slot kids[8];
    int nInt = 0, nPrim = 0;
    for (int i = 0; i < n; ++i)
      if (slots[i].ref >= 0) {
        Bvh8Slot& k = kids[nInt++];
        std::memcpy(k.box, slots[i].box, sizeof(k.box));
        k.ref = slots[i].ref;
        k.tri0 = k.tri1 = -1;
      }
    for (int i = 0; i < n; ++i) {
      if (slots[i].ref >= 0) continue;
      const uint32_t x = uint32_t(~slots[i].ref);
      const int firstTri = int(x >> 2), cnt = int(x & 3u) + 1;
      for (int j = 0; j < cnt; j += 2) {
        Bvh8Slot& k = kids[nInt + nPrim++];
        k.ref = -1;
        k.tri0 = firstTri + j;
        k.tri1 = j + 1 < cnt ? firstTri + j + 1 : -1;
        if (k.tri1 >= (1 << 28)) return -1;
        TriPairBox(tris, k.tri0, k.tri1, k.box);
      }
    }
    const int nk = nInt + nPrim;
    float origin[3], ext[3];
    for (int k = 0; k < 3; ++k) {
      for (int i = 0; i < nk; ++i) HwGrow(&kids[i].box[k], &kids[i].box[k + 3]);
      float lo = INFINITY, hi = -INFINITY;
      for (int i = 0; i < nk; ++i) {
        lo = std::min(lo, kids[i].box[k]);
        hi = std::max(hi, kids[i].box[k + 3]);
      }
      origin[k] = lo;
      // Round the extent up to a power of two (never zero).
      const float e = std::max(hi - lo, 1e-30f);
      ext[k] = [](uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }(
          (FloatBits(e) + 0x7fffffu) & 0x7f800000u);
      // Guard the rounding of origin + ext against falling short of hi.
      while (origin[k] + ext[k] < hi) ext[k] *= 2.0f;
    }
    // Pack the pairs into as few compressed primitive nodes as fit; a pair's
    // child type is its index in its node, and the last pair of a node steps
    // to the next node (size 1), the others stay (size 0).
    Bvh8Packed packs[8];
    int nPack = 0, pairIdx[8] = {0}, lastInPack[8] = {0};
    for (int i = 0; i < nPrim; ++i) {
      const Bvh8Slot& k = kids[nInt + i];
      if (nPack == 0 || !Bvh8PackAdd(tris, k.tri0, k.tri1, &packs[nPack - 1])) {
        packs[nPack] = Bvh8Packed{};
        if (!Bvh8PackAdd(tris, k.tri0, k.tri1, &packs[nPack])) return -1;
        ++nPack;
      }
      pairIdx[i] = packs[nPack - 1].pairs - 1;
    }
    for (int i = 0; i < nPrim; ++i)
      lastInPack[i] = (i + 1 == nPrim) || pairIdx[i + 1] == 0;
    const int intBase = int(out->size());
    out->resize(out->size() + size_t(nInt));
    const int primBase = int(out->size());
    out->resize(out->size() + size_t(nPack));
    if (out->size() >= (size_t(1) << 28)) return -1;
    for (int i = 0; i < nPack; ++i) EncodeBvh8Packed(packs[i], &(*out)[size_t(primBase + i)]);
    HwBvh8Node& node = (*out)[size_t(t.node)];
    std::memset(&node, 0, sizeof(node));
    node.w[0] = HwBvh8Id(intBase, 0);
    node.w[1] = HwBvh8Id(primBase, 0);
    node.w[2] = 0xffffffffu;  // parent (unused)
    for (int k = 0; k < 3; ++k) node.w[3 + k] = FloatBits(origin[k]);
    node.w[6] = ((FloatBits(ext[0]) >> 23) & 0xffu) | (((FloatBits(ext[1]) >> 23) & 0xffu) << 8) |
                (((FloatBits(ext[2]) >> 23) & 0xffu) << 16) | (uint32_t(nk - 1) << 28);
    node.w[7] = 0x7f;  // no OBB
    for (int i = 0; i < 8; ++i) {
      uint32_t* c = &node.w[8 + i * 3];
      if (i >= nk) {
        c[0] = 0xffffffffu;
        c[1] = 0xfffu;
        c[2] = 0;
        continue;
      }
      if (i < nInt) {
        EncodeBvh8Child(origin, ext, kids[i].box, kHwBvh8Box, 1u, c);
      } else {
        const int p = pairIdx[i - nInt];
        EncodeBvh8Child(origin, ext, kids[i].box, uint32_t(p & 3) | (p >= 4 ? 8u : 0u),
                        lastInPack[i - nInt] ? 1u : 0u, c);
      }
      if (i < nInt) st.push_back({kids[i].ref, intBase + i});
    }
  }
  return first;
}

void HwBvh8InstanceBounds(const std::vector<WNode>& wideBlas, int blasRoot, const float w2o[12],
                          const float o2w[12], HwBvh8Instance* out) {
  std::memcpy(out->w2o, w2o, sizeof(out->w2o));
  const WNode& w = wideBlas[size_t(blasRoot)];
  HwSlot l = WideSlot(w, 0), r = WideSlot(w, 1);
  for (int k = 0; k < 3; ++k) {
    out->objBox[k] = std::min(l.box[k], r.box[k]);
    out->objBox[k + 3] = std::max(l.box[k + 3], r.box[k + 3]);
    out->worldBox[k] = INFINITY;
    out->worldBox[k + 3] = -INFINITY;
  }
  for (int c = 0; c < 8; ++c) {
    const float p[3] = {out->objBox[(c & 1) ? 3 : 0], out->objBox[(c & 2) ? 4 : 1],
                        out->objBox[(c & 4) ? 5 : 2]};
    for (int k = 0; k < 3; ++k) {
      const float x = o2w[k * 4] * p[0] + o2w[k * 4 + 1] * p[1] + o2w[k * 4 + 2] * p[2] + o2w[k * 4 + 3];
      out->worldBox[k] = std::min(out->worldBox[k], x);
      out->worldBox[k + 3] = std::max(out->worldBox[k + 3], x);
    }
  }
}

namespace {

// Origin, power-of-two extents and exponent/count word of a BVH8 node (or
// instance node) whose children have the (grown) boxes `boxes`.
void Bvh8Frame(const float (*boxes)[6], int nk, float origin[3], float ext[3], uint32_t* expCount) {
  for (int k = 0; k < 3; ++k) {
    float lo = INFINITY, hi = -INFINITY;
    for (int i = 0; i < nk; ++i) {
      lo = std::min(lo, boxes[i][k]);
      hi = std::max(hi, boxes[i][k + 3]);
    }
    origin[k] = lo;
    const float e = std::max(hi - lo, 1e-30f);
    uint32_t u = (FloatBits(e) + 0x7fffffu) & 0x7f800000u;
    std::memcpy(&ext[k], &u, 4);
    while (origin[k] + ext[k] < hi) ext[k] *= 2.0f;
  }
  *expCount = ((FloatBits(ext[0]) >> 23) & 0xffu) | (((FloatBits(ext[1]) >> 23) & 0xffu) << 8) |
              (((FloatBits(ext[2]) >> 23) & 0xffu) << 16) | (uint32_t(nk - 1) << 28);
}

}  // namespace

int AppendHwTlas8(const std::vector<WNode>& wide, int root,
                  const std::vector<HwBvh8Instance>& inst, std::vector<HwBvh8Node>* out) {
  if (root < 0 || size_t(root) >= wide.size() || inst.size() >= (size_t(1) << 24)) return -1;
  const auto slotCost = [](const HwSlot& s) {
    return s.ref >= 0 ? 1 : int(uint32_t(~s.ref) & 3u) + 1;
  };
  struct Task { int wnode, node; };
  const int first = int(out->size());
  out->push_back(HwBvh8Node{});
  std::vector<Task> st{{root, first}};
  while (!st.empty()) {
    const Task t = st.back();
    st.pop_back();
    const WNode& w = wide[size_t(t.wnode)];
    HwSlot slots[8];
    int n = 0, used = 0;
    slots[n++] = WideSlot(w, 0);
    used += slotCost(slots[0]);
    if (w.d[1] != w.d[0]) {
      slots[n++] = WideSlot(w, 1);
      used += slotCost(slots[1]);
    }
    for (;;) {
      int open = -1;
      float best = -1.0f;
      for (int i = 0; i < n; ++i) {
        if (slots[i].ref < 0) continue;
        const WNode& c = wide[size_t(slots[i].ref)];
        const int grow = slotCost(WideSlot(c, 0)) + slotCost(WideSlot(c, 1)) - 1;
        if (used + grow <= 8 && HwSlotArea(slots[i]) > best) {
          best = HwSlotArea(slots[i]);
          open = i;
        }
      }
      if (open < 0) break;
      const WNode& c = wide[size_t(slots[open].ref)];
      used += slotCost(WideSlot(c, 0)) + slotCost(WideSlot(c, 1)) - 1;
      slots[open] = WideSlot(c, 0);
      slots[n++] = WideSlot(c, 1);
    }
    float boxes[8][6];
    int refs[8], instIdx[8];
    int nInt = 0, nInst = 0;
    for (int i = 0; i < n; ++i)
      if (slots[i].ref >= 0) {
        std::memcpy(boxes[nInt], slots[i].box, sizeof(boxes[0]));
        refs[nInt++] = slots[i].ref;
      }
    for (int i = 0; i < n; ++i) {
      if (slots[i].ref >= 0) continue;
      const uint32_t x = uint32_t(~slots[i].ref);
      for (int j = 0; j < int(x & 3u) + 1; ++j) {
        const int ii = int(x >> 2) + j;
        if (size_t(ii) >= inst.size()) return -1;
        instIdx[nInst] = ii;
        std::memcpy(boxes[nInt + nInst], inst[size_t(ii)].worldBox, sizeof(boxes[0]));
        ++nInst;
      }
    }
    const int nk = nInt + nInst;
    for (int i = 0; i < nk; ++i)
      for (int k = 0; k < 3; ++k) HwGrow(&boxes[i][k], &boxes[i][k + 3]);
    float origin[3], ext[3];
    uint32_t expCount;
    Bvh8Frame(boxes, nk, origin, ext, &expCount);
    const int intBase = int(out->size());
    out->resize(out->size() + size_t(nInt));
    const int instBase = int(out->size());
    out->resize(out->size() + size_t(2 * nInst));
    if (out->size() >= (size_t(1) << 28)) return -1;
    for (int j = 0; j < nInst; ++j) {
      const HwBvh8Instance& in = inst[size_t(instIdx[j])];
      HwBvh8Node& node = (*out)[size_t(instBase + 2 * j)];
      std::memset(&node, 0, sizeof(node));
      std::memset(&(*out)[size_t(instBase + 2 * j + 1)], 0, sizeof(HwBvh8Node));
      for (int k = 0; k < 12; ++k) node.w[k] = FloatBits(in.w2o[k]);
      node.w[12] = 0;  // BLAS address (unused: the walk keeps its own roots)
      node.w[13] = 0;
      node.w[14] = 0xffffffffu;  // parent
      node.w[15] = (0xffu << 24) | uint32_t(instIdx[j]);  // cull mask | user data
      float ob[1][6];
      std::memcpy(ob[0], in.objBox, sizeof(ob[0]));
      for (int k = 0; k < 3; ++k) HwGrow(&ob[0][k], &ob[0][k + 3]);
      float io[3], ie[3];
      uint32_t iec;
      Bvh8Frame(ob, 1, io, ie, &iec);
      for (int k = 0; k < 3; ++k) node.w[16 + k] = FloatBits(io[k]);
      node.w[19] = iec;
      EncodeBvh8Child(io, ie, ob[0], kHwBvh8Box, 0u, &node.w[20]);
      for (int c = 1; c < 4; ++c) {
        node.w[20 + c * 3] = 0xffffffffu;
        node.w[21 + c * 3] = 0xfffu;
        node.w[22 + c * 3] = 0;
      }
    }
    HwBvh8Node& node = (*out)[size_t(t.node)];
    std::memset(&node, 0, sizeof(node));
    node.w[0] = HwBvh8Id(intBase, 0);
    node.w[1] = HwBvh8Id(instBase, 0);
    node.w[2] = 0xffffffffu;
    for (int k = 0; k < 3; ++k) node.w[3 + k] = FloatBits(origin[k]);
    node.w[6] = expCount;
    node.w[7] = 0x7f;
    for (int i = 0; i < 8; ++i) {
      uint32_t* c = &node.w[8 + i * 3];
      if (i >= nk) {
        c[0] = 0xffffffffu;
        c[1] = 0xfffu;
        c[2] = 0;
        continue;
      }
      if (i < nInt) {
        EncodeBvh8Child(origin, ext, boxes[i], kHwBvh8Box, 1u, c);
        st.push_back({refs[i], intBase + i});
      } else {
        EncodeBvh8Child(origin, ext, boxes[i], kHwBvh8Instance, 2u, c);
      }
    }
  }
  return first;
}

std::vector<Node> BuildTlas(std::vector<int>& idx, int count,
                            const std::vector<float>& cent,
                            const std::vector<float>& aabb) {
  if (count <= 0) return {};
  return BuildTlasPar(idx, 0, count, cent, aabb, 0);
}

}  // namespace lusdview
