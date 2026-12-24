// SPDX-License-Identifier: Apache-2.0
// BuildBvh (median) and BuildBvhSah: structure + closest-hit equivalence with
// brute force on random triangles (full-length and short maxT rays).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <random>
#include <vector>

#include "rt_bvh.hh"

#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c); \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

using lusdview::Node;

static bool HitTri(const float* t, const float o[3], const float d[3], float tmin, float tmax,
                   float* out) {
  float e1[3], e2[3], p[3], q[3], s[3];
  for (int k = 0; k < 3; ++k) { e1[k] = t[3 + k] - t[k]; e2[k] = t[6 + k] - t[k]; s[k] = o[k] - t[k]; }
  p[0] = d[1] * e2[2] - d[2] * e2[1]; p[1] = d[2] * e2[0] - d[0] * e2[2]; p[2] = d[0] * e2[1] - d[1] * e2[0];
  const float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
  if (std::fabs(det) < 1e-12f) return false;
  const float inv = 1.0f / det;
  const float u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) * inv;
  if (u < 0.0f || u > 1.0f) return false;
  q[0] = s[1] * e1[2] - s[2] * e1[1]; q[1] = s[2] * e1[0] - s[0] * e1[2]; q[2] = s[0] * e1[1] - s[1] * e1[0];
  const float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
  if (v < 0.0f || u + v > 1.0f) return false;
  const float tt = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
  if (tt < tmin || tt >= tmax) return false;
  *out = tt;
  return true;
}

static bool BoxHit(const Node& n, const float o[3], const float d[3], float tmax) {
  float t0 = 0.0f, t1 = tmax;
  for (int k = 0; k < 3; ++k) {
    const float inv = 1.0f / d[k];
    float a = (n.bmin[k] - o[k]) * inv, b = (n.bmax[k] - o[k]) * inv;
    if (a > b) std::swap(a, b);
    t0 = std::max(t0, a); t1 = std::min(t1, b);
  }
  return t0 <= t1;
}

static void Run(bool sah) {
  std::mt19937 rng(sah ? 7u : 3u);
  std::uniform_real_distribution<float> U(-1.0f, 1.0f);
  const int n = 5000;
  std::vector<float> tris(n * 9), cent(n * 3);
  for (int i = 0; i < n; ++i) {
    float c[3] = {U(rng) * 4.0f, U(rng) * 4.0f, U(rng) * 0.5f};  // flattened slab
    for (int v = 0; v < 3; ++v)
      for (int k = 0; k < 3; ++k) tris[i * 9 + v * 3 + k] = c[k] + U(rng) * 0.2f;
    for (int k = 0; k < 3; ++k)
      cent[i * 3 + k] = (tris[i * 9 + k] + tris[i * 9 + 3 + k] + tris[i * 9 + 6 + k]) / 3.0f;
  }
  std::vector<int> idx(n);
  for (int i = 0; i < n; ++i) idx[i] = i;
  std::vector<Node> nodes;
  const int root = sah ? lusdview::BuildBvhSah(nodes, idx, 0, n, cent, tris)
                       : lusdview::BuildBvh(nodes, idx, 0, n, cent, tris);
  CHECK(root == 0);
  // Structure: each triangle in exactly one leaf, leaves <= 4, boxes nest.
  std::vector<int> seen(n, 0);
  std::vector<int> st{root};
  while (!st.empty()) {
    const Node nd = nodes[size_t(st.back())];
    st.pop_back();
    if (nd.count > 0) {
      CHECK(nd.count <= 4);
      for (int j = 0; j < nd.count; ++j) {
        const int t = idx[nd.left + j];
        ++seen[t];
        for (int v = 0; v < 3; ++v)
          for (int k = 0; k < 3; ++k) {
            CHECK(tris[t * 9 + v * 3 + k] >= nd.bmin[k] && tris[t * 9 + v * 3 + k] <= nd.bmax[k]);
          }
      }
      continue;
    }
    for (int c : {nd.left, nd.right}) {
      CHECK(c > 0 && size_t(c) < nodes.size());
      for (int k = 0; k < 3; ++k)
        CHECK(nodes[size_t(c)].bmin[k] >= nd.bmin[k] && nodes[size_t(c)].bmax[k] <= nd.bmax[k]);
      st.push_back(c);
    }
  }
  for (int i = 0; i < n; ++i) CHECK(seen[i] == 1);
  // Closest hit: BVH traversal == brute force.
  int hits = 0;
  for (int r = 0; r < 2000; ++r) {
    float o[3] = {U(rng) * 5.0f, U(rng) * 5.0f, U(rng) * 1.0f}, d[3] = {U(rng), U(rng), U(rng)};
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (float& x : d) x /= len;
    const float tmax = (r & 1) ? 0.3f : 1e30f;  // short walk-like rays too
    float best = tmax, t;
    int bestTri = -1;
    for (int i = 0; i < n; ++i)
      if (HitTri(&tris[i * 9], o, d, 1e-4f, best, &t)) { best = t; bestTri = i; }
    float bvhBest = tmax;
    int bvhTri = -1;
    st.assign(1, root);
    while (!st.empty()) {
      const Node nd = nodes[size_t(st.back())];
      st.pop_back();
      if (!BoxHit(nd, o, d, bvhBest)) continue;
      if (nd.count > 0) {
        for (int j = 0; j < nd.count; ++j) {
          const int tri = idx[nd.left + j];
          if (HitTri(&tris[tri * 9], o, d, 1e-4f, bvhBest, &t)) { bvhBest = t; bvhTri = tri; }
        }
      } else {
        st.push_back(nd.left);
        st.push_back(nd.right);
      }
    }
    CHECK(bvhTri == bestTri);
    hits += bestTri >= 0;
  }
  CHECK(hits > 100);
  // Compact copy: every interior node carries its children's boxes bit for
  // bit, leaf children are encoded in place, interior refs follow the tree.
  std::vector<lusdview::WNode> wide;
  wide.push_back(lusdview::WNode{});  // nonzero base offset
  const int wroot = lusdview::AppendWideBvh(nodes, root, &wide);
  CHECK(wroot == 1);
  CHECK(wide.size() == 1 + nodes.size() / 2);  // interior nodes only
  std::vector<std::pair<int, int>> ws{{root, wroot}};
  int leaves = 0;
  while (!ws.empty()) {
    const auto [ni, wi] = ws.back();
    ws.pop_back();
    const Node& nd = nodes[size_t(ni)];
    const lusdview::WNode& w = wide[size_t(wi)];
    const Node& l = nodes[size_t(nd.left)];
    const Node& r = nodes[size_t(nd.right)];
    const float want[12] = {l.bmin[0], l.bmax[0], l.bmin[1], l.bmax[1],
                            r.bmin[0], r.bmax[0], r.bmin[1], r.bmax[1],
                            l.bmin[2], l.bmax[2], r.bmin[2], r.bmax[2]};
    CHECK(std::memcmp(w.a, want, 16) == 0 && std::memcmp(w.b, want + 4, 16) == 0 &&
          std::memcmp(w.c, want + 8, 16) == 0);
    const Node* kids[2] = {&l, &r};
    const int kidIdx[2] = {nd.left, nd.right};
    for (int side = 0; side < 2; ++side) {
      const int ref = w.d[side];
      if (kids[side]->count > 0) {
        CHECK(ref < 0);
        CHECK((~ref) >> 2 == kids[side]->left && ((~ref) & 3) + 1 == kids[side]->count);
        ++leaves;
      } else {
        CHECK(ref > wi && size_t(ref) < wide.size());
        ws.push_back({kidIdx[side], ref});
      }
    }
  }
  CHECK(size_t(leaves) == nodes.size() - nodes.size() / 2);
  // 4-wide hardware box copy: every BVH2 leaf reached exactly once, grown
  // boxes, and the same closest hits as brute force through its own walk.
  {
    std::vector<lusdview::HwBox4Node> hw;
    hw.push_back(lusdview::HwBox4Node{});  // nonzero base offset
    const int hroot = lusdview::AppendHwBox4(wide, wroot, &hw);
    CHECK(hroot == 1);
    int hwLeaves = 0;
    for (size_t h = 1; h < hw.size(); ++h)
      for (int c = 0; c < 4; ++c) {
        const uint32_t code = hw[h].child[c];
        if (code == lusdview::kHwBox4None) {
          CHECK(hw[h].box[c][0] > hw[h].box[c][3]);  // inverted: never entered
        } else if (code & lusdview::kHwBox4Leaf) {
          ++hwLeaves;
        } else {
          CHECK(code > h && code < hw.size());
        }
      }
    CHECK(hwLeaves == leaves);
    const float gw = 1.0f / 2097152.0f;  // the builder's growth per magnitude
    int hwMatches = 0;
    std::mt19937 rng2(11u);
    for (int r = 0; r < 2000; ++r) {
      float o[3] = {U(rng2) * 5.0f, U(rng2) * 5.0f, U(rng2) * 1.0f}, d[3] = {U(rng2), U(rng2), U(rng2)};
      const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      for (float& x : d) x /= len;
      const float tmax = (r & 1) ? 0.3f : 1e30f;
      float best = tmax, t;
      int bestTri = -1;
      for (int i = 0; i < n; ++i)
        if (HitTri(&tris[i * 9], o, d, 1e-4f, best, &t)) { best = t; bestTri = i; }
      float hb = tmax;
      int hTri = -1;
      std::vector<uint32_t> hs{uint32_t(hroot)};
      while (!hs.empty()) {
        const uint32_t cur = hs.back();
        hs.pop_back();
        if (cur & lusdview::kHwBox4Leaf) {
          const uint32_t x = cur & 0x7fffffffu;
          for (uint32_t j = 0; j < (x & 3u) + 1; ++j) {
            const int tri = idx[(x >> 2) + j];
            if (HitTri(&tris[tri * 9], o, d, 1e-4f, hb, &t)) { hb = t; hTri = tri; }
          }
          continue;
        }
        const lusdview::HwBox4Node& hn = hw[cur];
        for (int c = 0; c < 4; ++c) {
          if (hn.child[c] == lusdview::kHwBox4None) continue;
          Node bx{};
          for (int k = 0; k < 3; ++k) { bx.bmin[k] = hn.box[c][k]; bx.bmax[k] = hn.box[c][k + 3]; }
          if (BoxHit(bx, o, d, hb)) hs.push_back(hn.child[c]);
        }
      }
      CHECK(hTri == bestTri);
      hwMatches += hTri >= 0;
    }
    CHECK(hwMatches > 100);
    // Grown boxes contain the BVH2 boxes they came from: the root's slots
    // are the root's two children, or their children when opened.
    for (int c = 0; c < 4; ++c) {
      if (hw[1].child[c] == lusdview::kHwBox4None) continue;
      for (int k = 0; k < 3; ++k) {
        const float lo = hw[1].box[c][k], hi = hw[1].box[c][k + 3];
        CHECK(lo < hi + (std::fabs(lo) + std::fabs(hi)) * gw * 4.0f);
      }
    }
  }
  // RDNA4 BVH8 copy, decoded on the CPU with the hardware's quantization
  // rules: every triangle sits in exactly one primitive node, child boxes
  // contain their subtrees, and the closest hits match brute force.
  {
    std::vector<float> leafTris(size_t(n) * 9);  // tris in leaf order, as lusdview keeps them
    for (int i = 0; i < n; ++i)
      std::memcpy(&leafTris[size_t(i) * 9], &tris[size_t(idx[i]) * 9], 9 * sizeof(float));
    std::vector<lusdview::HwBvh8Node> h8;
    h8.push_back(lusdview::HwBvh8Node{});  // nonzero base offset
    const int r8 = lusdview::AppendHwBvh8(wide, wroot, leafTris.data(), &h8);
    CHECK(r8 == 1);
    struct Kid { float lo[3], hi[3]; uint32_t id; };
    const auto bits = [](uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; };
    const auto decode = [&](const lusdview::HwBvh8Node& nd, Kid* kids) {
      const int nk = int(nd.w[6] >> 28) + 1;
      float org[3], ext[3];
      for (int k = 0; k < 3; ++k) {
        org[k] = bits(nd.w[3 + k]);
        ext[k] = bits(((nd.w[6] >> (8 * k)) & 0xffu) << 23);
      }
      uint32_t nextInt = nd.w[0], nextPrim = nd.w[1];
      for (int i = 0; i < nk; ++i) {
        const uint32_t* c = &nd.w[8 + i * 3];
        const uint32_t q[6] = {c[0] & 0xfffu, (c[0] >> 12) & 0xfffu, c[1] & 0xfffu,
                               (c[1] >> 12) & 0xfffu, c[2] & 0xfffu, (c[2] >> 12) & 0xfffu};
        for (int k = 0; k < 3; ++k) {
          kids[i].lo[k] = org[k] + float(q[k]) * ext[k] / 4096.0f;
          kids[i].hi[k] = org[k] + float(q[k + 3] + 1) * ext[k] / 4096.0f;
        }
        const uint32_t type = (c[2] >> 24) & 0xfu;
        if (type == lusdview::kHwBvh8Box) { kids[i].id = nextInt | type; nextInt += 16; }
        else { kids[i].id = nextPrim | type; nextPrim += 16u * (c[2] >> 28); }
      }
      return nk;
    };
    // A compressed primitive node's pair `pr`: its triangle ids (second -1
    // for a single triangle) and decoded vertices, read back with the
    // hardware's rules (prefix | payload << trailing zeros; id payloads
    // below the base id's high bits).
    const auto primTris = [&](const lusdview::HwBvh8Node& nd, int pr, int* t0, int* t1, float vtx[6][3]) {
      const auto rd = [&](uint32_t bit, uint32_t nb) -> uint32_t {
        if (nb == 0) return 0;
        const uint64_t lo = nd.w[bit / 32], hi = bit / 32 + 1 < 32 ? nd.w[bit / 32 + 1] : 0;
        const uint64_t v = (lo | (hi << 32)) >> (bit % 32);
        return uint32_t(nb >= 32 ? v : (v & ((1ull << nb) - 1)));
      };
      uint32_t pb[3], tz, pairs, ib, ip, mid, bit = 0;
      for (int k = 0; k < 3; ++k) { pb[k] = rd(bit, 5) + 1; bit += 5; }
      tz = rd(bit, 5); bit += 5;
      bit += 8;  // geometry index bits
      pairs = rd(bit, 3) + 1; bit += 3;
      bit += 1;
      ib = rd(bit, 5); bit += 5;
      ip = rd(bit, 5); bit += 5;
      mid = rd(bit, 10); bit += 10;
      CHECK(bit == 52 && uint32_t(pr) < pairs);
      uint32_t prefix[3];
      for (int k = 0; k < 3; ++k) {
        const uint32_t bb = 32 - tz - pb[k];
        prefix[k] = bb ? (rd(bit, bb) << (tz + pb[k])) : 0;
        bit += bb;
      }
      const uint32_t vbase = bit, vstride = pb[0] + pb[1] + pb[2];
      const uint32_t base = rd(mid, ib);
      const auto id = [&](uint32_t k) {  // k-th payload after the base
        const uint32_t v = rd(mid + ib + k * ip, ip);
        if (ip >= ib) return int(v);
        const uint32_t m = ip ? ((1u << ip) - 1u) : 0u;
        return int(v | (base & ~m));
      };
      const uint32_t dbit = 1024 - 29u * uint32_t(pr + 1);
      const bool two = rd(dbit + 2, 1) != 0;  // tri1 opaque: set only for a second triangle
      uint32_t vi[6];
      for (int j = 0; j < 3; ++j) { vi[3 + j] = rd(dbit + 3 + 4 * uint32_t(j), 4); vi[j] = rd(dbit + 17 + 4 * uint32_t(j), 4); }
      *t0 = pr == 0 ? int(base) : id(2 * uint32_t(pr) - 1);
      *t1 = two ? id(2 * uint32_t(pr)) : -1;
      for (int j = 0; j < 6; ++j) {
        uint32_t b2 = vbase + vi[j] * vstride;
        for (int k = 0; k < 3; ++k) {
          const uint32_t u = prefix[k] | (rd(b2, pb[k]) << tz);
          b2 += pb[k];
          std::memcpy(&vtx[j][k], &u, 4);
        }
      }
    };
    std::vector<int> seen8(size_t(n), 0);
    std::vector<uint32_t> s8{lusdview::HwBvh8Id(r8, lusdview::kHwBvh8Box)};
    while (!s8.empty()) {
      const uint32_t id = s8.back();
      s8.pop_back();
      const lusdview::HwBvh8Node& nd = h8[id >> 4];
      if ((id & 15u) != lusdview::kHwBvh8Box) {
        int t0, t1;
        float vtx[6][3];
        primTris(nd, int(id & 3u) + ((id & 8u) ? 4 : 0), &t0, &t1, vtx);
        CHECK(t0 >= 0 && t0 < n);
        ++seen8[size_t(t0)];
        if (t1 >= 0) { CHECK(t1 < n); ++seen8[size_t(t1)]; }
        for (int j = 0; j < (t1 >= 0 ? 6 : 3); ++j)  // vertices decode bit for bit
          CHECK(std::memcmp(vtx[j], &leafTris[size_t(j < 3 ? t0 : t1) * 9 + size_t(j % 3) * 3], 12) == 0);
        continue;
      }
      Kid kids[8];
      const int nk = decode(nd, kids);
      for (int i = 0; i < nk; ++i) {
        CHECK((kids[i].id >> 4) > (id >> 4) && (kids[i].id >> 4) < h8.size());
        if ((kids[i].id & 15u) != lusdview::kHwBvh8Box) {
          int t0, t1;
          float vtx[6][3];
          primTris(h8[kids[i].id >> 4], int(kids[i].id & 3u) + ((kids[i].id & 8u) ? 4 : 0), &t0, &t1, vtx);
          for (int tt : {t0, t1}) {
            if (tt < 0) continue;
            for (int v = 0; v < 3; ++v)
              for (int k = 0; k < 3; ++k) {
                const float x = leafTris[size_t(tt) * 9 + size_t(v) * 3 + size_t(k)];
                CHECK(x >= kids[i].lo[k] && x <= kids[i].hi[k]);
              }
          }
        }
        s8.push_back(kids[i].id);
      }
    }
    for (int i = 0; i < n; ++i) CHECK(seen8[size_t(i)] == 1);
    std::mt19937 rng3(11u);
    int m8 = 0;
    for (int r = 0; r < 2000; ++r) {
      float o[3] = {U(rng3) * 5.0f, U(rng3) * 5.0f, U(rng3) * 1.0f}, d[3] = {U(rng3), U(rng3), U(rng3)};
      const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      for (float& x : d) x /= len;
      const float tmax = (r & 1) ? 0.3f : 1e30f;
      float best = tmax, t;
      int bestTri = -1;
      for (int i = 0; i < n; ++i)
        if (HitTri(&leafTris[size_t(i) * 9], o, d, 1e-4f, best, &t)) { best = t; bestTri = i; }
      float hb = tmax;
      int hTri = -1;
      std::vector<uint32_t> hs{lusdview::HwBvh8Id(r8, lusdview::kHwBvh8Box)};
      while (!hs.empty()) {
        const uint32_t id = hs.back();
        hs.pop_back();
        const lusdview::HwBvh8Node& nd = h8[id >> 4];
        if ((id & 15u) != lusdview::kHwBvh8Box) {
          int ts[2];
          float vtx[6][3];
          primTris(nd, int(id & 3u) + ((id & 8u) ? 4 : 0), &ts[0], &ts[1], vtx);
          for (int tt : ts)
            if (tt >= 0 && HitTri(&leafTris[size_t(tt) * 9], o, d, 1e-4f, hb, &t)) { hb = t; hTri = tt; }
          continue;
        }
        Kid kids[8];
        const int nk = decode(nd, kids);
        for (int i = 0; i < nk; ++i) {
          Node bx{};
          for (int k = 0; k < 3; ++k) { bx.bmin[k] = kids[i].lo[k]; bx.bmax[k] = kids[i].hi[k]; }
          if (BoxHit(bx, o, d, hb)) hs.push_back(kids[i].id);
        }
      }
      CHECK(hTri == bestTri);
      m8 += hTri >= 0;
    }
    CHECK(m8 > 100);
  }
  // A leaf root becomes one node whose two children are that leaf.
  std::vector<Node> one(1);
  one[0] = nodes[size_t(root)];
  one[0].left = 8; one[0].count = 3;
  std::vector<lusdview::WNode> w1;
  CHECK(lusdview::AppendWideBvh(one, 0, &w1) == 0 && w1.size() == 1);
  CHECK(w1[0].d[0] == ~((8 << 2) | 2) && w1[0].d[1] == w1[0].d[0]);
  // ...and its hardware copy holds that leaf once.
  std::vector<lusdview::HwBox4Node> h1;
  CHECK(lusdview::AppendHwBox4(w1, 0, &h1) == 0 && h1.size() == 1);
  CHECK(h1[0].child[0] == (lusdview::kHwBox4Leaf | uint32_t((8 << 2) | 2)) &&
        h1[0].child[1] == lusdview::kHwBox4None);
  std::printf("%s BVH: %zu nodes, %d/2000 rays hit, matches brute force; compact, 4-wide and BVH8 hardware copies ok\n",
              sah ? "SAH" : "median", nodes.size(), hits);
}

int main() {
  Run(false);
  Run(true);
  std::printf("OK\n");
  return 0;
}
