// SPDX-License-Identifier: Apache-2.0
// BuildBvh (median) and BuildBvhSah: structure + closest-hit equivalence with
// brute force on random triangles (full-length and short maxT rays).
#include <cmath>
#include <cstdio>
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
  std::printf("%s BVH: %zu nodes, %d/2000 rays hit, matches brute force\n",
              sah ? "SAH" : "median", nodes.size(), hits);
}

int main() {
  Run(false);
  Run(true);
  std::printf("OK\n");
  return 0;
}
