// SPDX-License-Identifier: Apache-2.0
// See subd_raster.hh.

#include "subd_raster.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace lusdview {

namespace {

// Corner `slot` of a face in face-parameter space: the unit square for quads,
// a regular n-gon otherwise (raytrace.comp subdCornerPos).
void CornerPos(uint32_t slot, uint32_t n, bool quad, float* x, float* y) {
  if (quad) {
    *x = (slot == 1u || slot == 2u) ? 1.0f : 0.0f;
    *y = (slot == 2u || slot == 3u) ? 1.0f : 0.0f;
    return;
  }
  const double ang = 6.283185307179586 * double(slot) / double(std::max(n, 1u));
  *x = static_cast<float>(std::cos(ang));
  *y = static_cast<float>(std::sin(ang));
}

// Patch parameter (u, v) -> face position q (raytrace.comp subdCageHit).
void FacePoint(const DrawSubdPatchCPU& p, float u, float v, bool quad, float* qx,
               float* qy) {
  const float s = std::min(1.0f, std::max(0.0f, p.origin[0] + u * p.du[0] + v * p.dv[0]));
  const float t = std::min(1.0f, std::max(0.0f, p.origin[1] + u * p.du[1] + v * p.dv[1]));
  if (quad || p.corners < 3) {
    *qx = s;
    *qy = t;
    return;
  }
  const uint32_t n = p.corners;
  const uint32_t j = p.subface % n, jn = (j + 1u) % n, jp = (j + n - 1u) % n;
  const float wa = (1 - s) * (1 - t), wb = s * (1 - t), wc = s * t, wd = (1 - s) * t;
  float ax, ay, bx, by, cx, cy;
  CornerPos(j, n, false, &ax, &ay);
  CornerPos(jn, n, false, &bx, &by);
  CornerPos(jp, n, false, &cx, &cy);
  float qx_ = ax * (wa + 0.5f * wb + 0.5f * wd) + bx * (0.5f * wb) + cx * (0.5f * wd);
  float qy_ = ay * (wa + 0.5f * wb + 0.5f * wd) + by * (0.5f * wb) + cy * (0.5f * wd);
  float mx = 0, my = 0;
  for (uint32_t i = 0; i < n; ++i) {
    float x, y;
    CornerPos(i, n, false, &x, &y);
    mx += x;
    my += y;
  }
  *qx = qx_ + mx * (wc / float(n));
  *qy = qy_ + my * (wc / float(n));
}

// Bicubic Bezier patch (cp[(4 j + i) * 3], i along u): position and partials.
void EvalPatch(const float* cp, float u, float v, float P[3], float Pu[3], float Pv[3]) {
  auto bern = [](float t, float b[4], float d[4]) {
    const float s = 1 - t;
    b[0] = s * s * s;
    b[1] = 3 * t * s * s;
    b[2] = 3 * t * t * s;
    b[3] = t * t * t;
    d[0] = -3 * s * s;
    d[1] = 3 * s * s - 6 * t * s;
    d[2] = 6 * t * s - 3 * t * t;
    d[3] = 3 * t * t;
  };
  float bu[4], du[4], bv[4], dv[4];
  bern(u, bu, du);
  bern(v, bv, dv);
  for (int a = 0; a < 3; ++a) P[a] = Pu[a] = Pv[a] = 0.0f;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      const float* c = cp + (4 * j + i) * 3;
      for (int a = 0; a < 3; ++a) {
        P[a] += bu[i] * bv[j] * c[a];
        Pu[a] += du[i] * bv[j] * c[a];
        Pv[a] += bu[i] * dv[j] * c[a];
      }
    }
}

}  // namespace

int SubdRasterGrid() {
  static const int grid = [] {
    const char* e = std::getenv("LUSDVIEW_SUBD_RASTER_GRID");
    const int g = e ? std::atoi(e) : 2;
    return std::min(8, std::max(1, g));
  }();
  return grid;
}

bool BuildSubdRasterMesh(const DrawMeshCPU& cage, int grid, DrawMeshCPU* out,
                         std::string* why) {
  const DrawSubdCPU& sd = cage.subd;
  const size_t ntri = cage.indices.size() / 3;
  const size_t nv = cage.vertices.size();
  if (sd.patches.empty() || sd.bezier.size() != sd.patches.size() * 48 ||
      sd.triFace.size() != ntri || sd.triSlots.size() != ntri || ntri == 0) {
    if (why) *why = "patch table does not match the cage";
    return false;
  }
  grid = std::min(8, std::max(1, grid));

  // Base face -> its cage triangles, and cage triangle -> submesh.
  uint32_t nface = 0;
  for (uint32_t f : sd.triFace) nface = std::max(nface, f + 1u);
  std::vector<uint32_t> faceStart(size_t(nface) + 1, 0), faceTris(ntri);
  for (uint32_t f : sd.triFace) ++faceStart[f + 1];
  for (size_t f = 0; f < nface; ++f) faceStart[f + 1] += faceStart[f];
  {
    std::vector<uint32_t> fill(faceStart.begin(), faceStart.end() - 1);
    for (size_t t = 0; t < ntri; ++t) faceTris[fill[sd.triFace[t]]++] = uint32_t(t);
  }
  std::vector<uint32_t> triSub(ntri, 0);
  for (size_t s = 0; s < cage.submeshes.size(); ++s) {
    const DrawSubmesh& sm = cage.submeshes[s];
    for (uint32_t k = sm.indexOffset / 3; k < (sm.indexOffset + sm.indexCount) / 3 && k < ntri; ++k)
      triSub[k] = uint32_t(s);
  }

  // Every scalar field (names, transform, material, flags, bounds) from the
  // cage; the geometry and its per-vertex / per-triangle streams are rebuilt
  // below, and deformation data dropped (--subd-direct covers static meshes).
  *out = cage;
  out->vertices.clear();
  out->indices.clear();
  out->submeshes.clear();
  out->vertexColors.clear();
  out->vertexAlpha.clear();
  out->tangents.clear();
  out->binormals.clear();
  out->geomProps.clear();
  out->uv1.clear();
  out->sourceFaceId.clear();
  out->morphs.clear();
  out->morphOffsetCount.clear();
  out->morphDeltaHalf.clear();
  out->morphChannelId.clear();
  out->morphChannelCount = 0;
  out->morphTargetChannels.clear();
  out->morphInfluence.clear();
  out->jointIdx.clear();
  out->jointWt.clear();
  out->influenceOffsetCount.clear();
  out->influenceTexels.clear();
  out->maxInfluencesPerVertex = 0;
  out->subd = DrawSubdCPU{};
  out->ribbon = DrawRibbonCPU{};
  out->pickPositions.clear();
  out->pickIndices.clear();
  out->prototypeLods.clear();
  out->uploadedVertexFingerprint = out->uploadedTopologyFingerprint = 0;
  out->uploadedVertexCount = 0;
  out->geometricNormal = false;  // the patch normals are exact
  const bool hasUv1 = cage.uv1.size() == nv * 2;
  const bool hasFaceId = cage.sourceFaceId.size() == ntri;
  const bool hasColor = cage.vertexColors.size() == nv * 3;
  const bool hasAlpha = cage.vertexAlpha.size() == nv;
  const bool hasTan = cage.tangents.size() == nv * 3 && cage.binormals.size() == nv * 3;
  std::vector<const DrawGeomPropCPU*> props;
  for (const DrawGeomPropCPU& g : cage.geomProps)
    if (g.components > 0 && g.values.size() == nv * g.components) {
      props.push_back(&g);
      out->geomProps.push_back(DrawGeomPropCPU{});
      out->geomProps.back().name = g.name;
      out->geomProps.back().components = g.components;
    }

  const size_t npatch = sd.patches.size();
  const size_t per = size_t(grid + 1) * size_t(grid + 1);
  out->vertices.reserve(npatch * per);
  std::vector<std::vector<uint32_t>> subIdx(std::max<size_t>(1, cage.submeshes.size()));
  std::vector<uint32_t> cell(per);
  // Patch corners (quantized positions), to tell the coarse side of a
  // transition edge: its midpoint is a corner of the finer neighbours.
  float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
  for (size_t k = 0; k < sd.bezier.size(); k += 3)
    for (int a = 0; a < 3; ++a) {
      lo[a] = std::min(lo[a], sd.bezier[k + a]);
      hi[a] = std::max(hi[a], sd.bezier[k + a]);
    }
  const float diag = std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                               (hi[2] - lo[2]) * (hi[2] - lo[2]));
  const double quantum = std::max(1e-12, double(diag) * 1e-5);
  auto keyOf = [&](const float P[3], int dx, int dy, int dz) {
    const int64_t x = int64_t(std::floor(P[0] / quantum)) + dx,
                  y = int64_t(std::floor(P[1] / quantum)) + dy,
                  z = int64_t(std::floor(P[2] / quantum)) + dz;
    return uint64_t(x) * 0x9E3779B97F4A7C15ull ^ uint64_t(y) * 0xC2B2AE3D27D4EB4Full ^
           uint64_t(z) * 0x165667B19E3779F9ull;
  };
  std::unordered_set<uint64_t> corners;
  if (!sd.transition.empty()) {
    corners.reserve(npatch * 4);
    for (size_t p = 0; p < npatch; ++p) {
      const float* cp = &sd.bezier[p * 48];
      for (int k : {0, 3, 12, 15}) corners.insert(keyOf(cp + k * 3, 0, 0, 0));
    }
  }
  auto isCorner = [&](const float P[3]) {
    for (int dx = -1; dx <= 1; ++dx)
      for (int dy = -1; dy <= 1; ++dy)
        for (int dz = -1; dz <= 1; ++dz)
          if (corners.count(keyOf(P, dx, dy, dz))) return true;
    return false;
  };
  std::vector<std::vector<uint32_t>> subFace(subIdx.size());  // per triangle
  for (size_t p = 0; p < npatch; ++p) {
    const DrawSubdPatchCPU& pr = sd.patches[p];
    if (pr.face >= nface) continue;
    const bool quad = pr.subface == 0xFFFF && pr.corners == 4;
    const uint32_t t0 = faceStart[pr.face], t1 = faceStart[pr.face + 1];
    if (t0 == t1) continue;
    const float* cp = &sd.bezier[p * 48];
    // Winding: match the base face's first cage triangle.
    bool flip = false;
    {
      const uint32_t* ix = &cage.indices[size_t(faceTris[t0]) * 3];
      const DrawVertex &a = cage.vertices[ix[0]], &b = cage.vertices[ix[1]],
                       &c = cage.vertices[ix[2]];
      const float e1[3] = {b.px - a.px, b.py - a.py, b.pz - a.pz};
      const float e2[3] = {c.px - a.px, c.py - a.py, c.pz - a.pz};
      const float gn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                           e1[0] * e2[1] - e1[1] * e2[0]};
      float P[3], Pu[3], Pv[3];
      EvalPatch(cp, 0.5f, 0.5f, P, Pu, Pv);
      const float pn[3] = {Pu[1] * Pv[2] - Pu[2] * Pv[1], Pu[2] * Pv[0] - Pu[0] * Pv[2],
                           Pu[0] * Pv[1] - Pu[1] * Pv[0]};
      flip = gn[0] * pn[0] + gn[1] * pn[1] + gn[2] * pn[2] < 0.0f;
    }
    uint32_t sub = 0, faceId = 0;
    // One grid vertex at patch parameter (u, v): position and normal from
    // the patch, attributes from the cage triangle holding its face point.
    auto vertexAt = [&](float u, float v, bool first) -> uint32_t {
      float P[3], Pu[3], Pv[3];
      EvalPatch(cp, u, v, P, Pu, Pv);
      float n[3] = {Pu[1] * Pv[2] - Pu[2] * Pv[1], Pu[2] * Pv[0] - Pu[0] * Pv[2],
                    Pu[0] * Pv[1] - Pu[1] * Pv[0]};
      float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
      if (!(l > 1e-30f)) {
        // Degenerate partial (patch corner at an extraordinary vertex):
        // step inward for the normal.
        float Q[3], Qu[3], Qv[3];
        EvalPatch(cp, 0.5f * u + 0.25f, 0.5f * v + 0.25f, Q, Qu, Qv);
        n[0] = Qu[1] * Qv[2] - Qu[2] * Qv[1];
        n[1] = Qu[2] * Qv[0] - Qu[0] * Qv[2];
        n[2] = Qu[0] * Qv[1] - Qu[1] * Qv[0];
        l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
      }
      const float sgn = (flip ? -1.0f : 1.0f) / (l > 1e-30f ? l : 1.0f);
      // Face parameter -> best cage triangle of the face + barycentrics.
      float qx, qy;
      FacePoint(pr, u, v, quad, &qx, &qy);
      float best = -1e30f, b1 = 0, b2 = 0;
      uint32_t tri = faceTris[t0];
      for (uint32_t k = t0; k < t1 && k < t0 + 64u; ++k) {
        const uint32_t t = faceTris[k];
        const uint32_t sl = sd.triSlots[t];
        const uint32_t s0 = sl & 0xFFu, s1 = (sl >> 8) & 0xFFu, s2 = (sl >> 16) & 0xFFu;
        if (s0 == 0xFFu || s1 == 0xFFu || s2 == 0xFFu) continue;
        float ax, ay, bx, by, cx, cy;
        CornerPos(s0, pr.corners, quad, &ax, &ay);
        CornerPos(s1, pr.corners, quad, &bx, &by);
        CornerPos(s2, pr.corners, quad, &cx, &cy);
        const float det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
        if (std::fabs(det) < 1e-12f) continue;
        const float l1 = ((qx - ax) * (cy - ay) - (cx - ax) * (qy - ay)) / det;
        const float l2 = ((bx - ax) * (qy - ay) - (qx - ax) * (by - ay)) / det;
        const float mn = std::min({l1, l2, 1.0f - l1 - l2});
        if (mn > best) {
          best = mn;
          tri = t;
          b1 = std::min(1.0f, std::max(0.0f, l1));
          b2 = std::min(1.0f - b1, std::max(0.0f, l2));
        }
      }
      if (first) {
        sub = triSub[tri];
        faceId = hasFaceId ? cage.sourceFaceId[tri] : 0u;
      }
      const uint32_t* ix = &cage.indices[size_t(tri) * 3];
      const float w[3] = {1.0f - b1 - b2, b1, b2};
      DrawVertex dv{};
      dv.px = P[0]; dv.py = P[1]; dv.pz = P[2];
      dv.nx = n[0] * sgn; dv.ny = n[1] * sgn; dv.nz = n[2] * sgn;
      for (int k = 0; k < 3; ++k) {
        dv.u += w[k] * cage.vertices[ix[k]].u;
        dv.v += w[k] * cage.vertices[ix[k]].v;
      }
      auto lerp = [&](const std::vector<float>& src, size_t comps, std::vector<float>* dst) {
        for (size_t c = 0; c < comps; ++c) {
          float acc = 0;
          for (int k = 0; k < 3; ++k) acc += w[k] * src[size_t(ix[k]) * comps + c];
          dst->push_back(acc);
        }
      };
      if (hasColor) lerp(cage.vertexColors, 3, &out->vertexColors);
      if (hasUv1) lerp(cage.uv1, 2, &out->uv1);
      if (hasAlpha) lerp(cage.vertexAlpha, 1, &out->vertexAlpha);
      if (hasTan) {
        lerp(cage.tangents, 3, &out->tangents);
        lerp(cage.binormals, 3, &out->binormals);
      }
      for (size_t g = 0; g < props.size(); ++g)
        lerp(props[g]->values, props[g]->components, &out->geomProps[g].values);
      out->vertices.push_back(dv);
      return uint32_t(out->vertices.size() - 1);
    };
    for (int jv = 0; jv <= grid; ++jv)
      for (int iu = 0; iu <= grid; ++iu)
        cell[size_t(jv) * size_t(grid + 1) + size_t(iu)] =
            vertexAt(float(iu) / float(grid), float(jv) / float(grid), iu == 0 && jv == 0);
    // Coarse side of a transition edge (bit0 u=0, bit1 u=1, bit2 v=0, bit3
    // v=1): the finer neighbour has a vertex at every segment midpoint.
    const uint8_t tbits = p < sd.transition.size() ? sd.transition[p] : 0;
    bool coarse[4] = {false, false, false, false};
    for (int e = 0; e < 4; ++e)
      if (tbits & (1u << e)) {
        const float mu = e == 0 ? 0.0f : e == 1 ? 1.0f : 0.5f;
        const float mv = e == 2 ? 0.0f : e == 3 ? 1.0f : 0.5f;
        float P[3], Pu[3], Pv[3];
        EvalPatch(cp, mu, mv, P, Pu, Pv);
        coarse[e] = isCorner(P);
      }
    const size_t si = std::min<size_t>(sub, subIdx.size() - 1);
    std::vector<uint32_t>& dst = subIdx[si];
    auto tri3 = [&](uint32_t x, uint32_t y, uint32_t z) {
      if (flip) dst.insert(dst.end(), {x, z, y});
      else dst.insert(dst.end(), {x, y, z});
      if (hasFaceId) subFace[si].push_back(faceId);
    };
    const float g = float(grid);
    for (int jv = 0; jv < grid; ++jv)
      for (int iu = 0; iu < grid; ++iu) {
        const uint32_t a = cell[size_t(jv) * (grid + 1) + iu], b = a + 1u,
                       d = cell[size_t(jv + 1) * (grid + 1) + iu], c = d + 1u;
        // Cell edges on a coarse transition edge: bottom (a-b) v=0, right
        // (b-c) u=1, top (c-d) v=1, left (d-a) u=0.
        const bool split[4] = {jv == 0 && coarse[2], iu == grid - 1 && coarse[1],
                               jv == grid - 1 && coarse[3], iu == 0 && coarse[0]};
        if (!split[0] && !split[1] && !split[2] && !split[3]) {
          tri3(a, b, c);
          tri3(a, c, d);
          continue;
        }
        // Fan from the cell centre over the corners and edge midpoints.
        const float u0 = float(iu) / g, u1 = float(iu + 1) / g;
        const float v0 = float(jv) / g, v1 = float(jv + 1) / g;
        const float um = 0.5f * (u0 + u1), vm = 0.5f * (v0 + v1);
        std::vector<uint32_t> ring{a};
        if (split[0]) ring.push_back(vertexAt(um, v0, false));
        ring.push_back(b);
        if (split[1]) ring.push_back(vertexAt(u1, vm, false));
        ring.push_back(c);
        if (split[2]) ring.push_back(vertexAt(um, v1, false));
        ring.push_back(d);
        if (split[3]) ring.push_back(vertexAt(u0, vm, false));
        const uint32_t ctr = vertexAt(um, vm, false);
        for (size_t k = 0; k < ring.size(); ++k) tri3(ctr, ring[k], ring[(k + 1) % ring.size()]);
      }
  }
  // Submeshes in the cage's order.
  for (size_t s = 0; s < subIdx.size(); ++s) {
    DrawSubmesh sm;
    if (s < cage.submeshes.size()) sm = cage.submeshes[s];
    sm.indexOffset = uint32_t(out->indices.size());
    sm.indexCount = uint32_t(subIdx[s].size());
    out->indices.insert(out->indices.end(), subIdx[s].begin(), subIdx[s].end());
    if (hasFaceId)
      out->sourceFaceId.insert(out->sourceFaceId.end(), subFace[s].begin(), subFace[s].end());
    out->submeshes.push_back(sm);
  }
  // One source prim spanning the whole mesh keeps its range; merged meshes
  // (several prims) lose per-prim vertex ranges.
  if (out->sourcePrims.size() == 1) {
    out->sourcePrims[0].vertexBase = 0;
    out->sourcePrims[0].vertexCount = uint32_t(out->vertices.size());
    out->sourcePrims[0].wireBase = out->sourcePrims[0].wireCount = 0;
  } else {
    out->sourcePrims.clear();
  }
  if (out->indices.empty()) {
    if (why) *why = "no patch could be mapped to the cage";
    return false;
  }
  return true;
}

}  // namespace lusdview
