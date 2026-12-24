// SPDX-License-Identifier: Apache-2.0
// See subd_words.hh.

#include "subd_words.hh"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "lightrt_c_subd.h"
#include "lightrt_ribbon_kernel.h"

namespace lusdview {

namespace {

uint32_t FloatBits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}

// Bezier patch sub-rectangle splitting (see the header comment).
constexpr int kSubdMaxSplitLevel = 6;    // per parameter direction
constexpr float kSubdSplitGain = 0.7f;   // split only if child area sum < 70%
constexpr size_t kSubdMaxBoxesPerPatch = 8;  // memory cap, averaged per mesh

// Cubic sub-curve on [a, b] of p[0..3] (stride `st` doubles), in place.
void CropCubic(double* p, int st, double a, double b) {
  auto split = [&](double t, bool keepLeft) {
    double q0 = p[0], q1 = p[st], q2 = p[2 * st], q3 = p[3 * st];
    double r01 = q0 + (q1 - q0) * t, r12 = q1 + (q2 - q1) * t,
           r23 = q2 + (q3 - q2) * t;
    double s0 = r01 + (r12 - r01) * t, s1 = r12 + (r23 - r12) * t;
    double m = s0 + (s1 - s0) * t;
    if (keepLeft) {
      p[st] = r01; p[2 * st] = s0; p[3 * st] = m;
    } else {
      p[0] = m; p[st] = s1; p[2 * st] = r23;
    }
  };
  if (b < 1.0) split(b, true);
  if (a > 0.0) split(a / b, false);
}

struct SubdRect {
  uint32_t lu, iu, lv, iv;
  double u0() const { return double(iu) / double(1u << lu); }
  double u1() const { return double(iu + 1) / double(1u << lu); }
  double v0() const { return double(iv) / double(1u << lv); }
  double v1() const { return double(iv + 1) / double(1u << lv); }
  uint32_t code() const { return lu | (iu << 3) | (lv << 10) | (iv << 13); }
};

// Bounds of the control points of patch `cp` (48 floats, point (i,j) at
// (4*j+i)*3) cropped to `r`; Bezier patches lie in their control hull.
void CroppedBounds(const float* cp, const SubdRect& r, double mn[3], double mx[3]) {
  double q[48];
  for (int k = 0; k < 48; ++k) q[k] = cp[k];
  for (int j = 0; j < 4; ++j)      // rows along u
    for (int c = 0; c < 3; ++c) CropCubic(q + j * 12 + c, 3, r.u0(), r.u1());
  for (int i = 0; i < 4; ++i)      // columns along v
    for (int c = 0; c < 3; ++c) CropCubic(q + i * 3 + c, 12, r.v0(), r.v1());
  for (int c = 0; c < 3; ++c) { mn[c] = q[c]; mx[c] = q[c]; }
  for (int k = 1; k < 16; ++k)
    for (int c = 0; c < 3; ++c) {
      mn[c] = std::min(mn[c], q[k * 3 + c]);
      mx[c] = std::max(mx[c], q[k * 3 + c]);
    }
}

double HalfArea(const double mn[3], const double mx[3]) {
  const double x = mx[0] - mn[0], y = mx[1] - mn[1], z = mx[2] - mn[2];
  return x * y + y * z + z * x;
}

}  // namespace

bool BuildSubdWords(const DrawSubdCPU& sd, size_t ntri, SubdWordsBuild* out,
                    std::string* why) {
  *out = SubdWordsBuild{};
  const size_t npatch = sd.patches.size();
  if (npatch == 0 || sd.bezier.size() != npatch * 48 || sd.triFace.size() != ntri ||
      sd.triSlots.size() != ntri) {
    if (why)
      *why = std::to_string(npatch) + " patches but the cage map does not match the mesh (" +
             std::to_string(ntri) + " triangles)";
    return false;
  }
  char err[256] = {0};
  const bool haveWcp =
      sd.transition.size() == npatch &&
      std::any_of(sd.transition.begin(), sd.transition.end(), [](uint8_t b) { return b != 0; });
  lrt_subd_scene* scene =
      lrt_subd_scene_build(sd.bezier.data(), haveWcp ? sd.transition.data() : nullptr,
                           static_cast<uint32_t>(npatch), nullptr, err, sizeof(err));
  if (!scene) {
    if (why) *why = std::string("patch BVH build failed: ") + err;
    return false;
  }
  lrt_subd_image img;
  lrt_subd_scene_image(scene, &img);

  // Patch sub-rectangles -> procedural AABBs.
  std::vector<float> aabbs;
  std::vector<uint32_t> prims;
  float rootAbs = 0.0f;
  for (float f : sd.bezier) rootAbs = std::max(rootAbs, std::fabs(f));
  // Boxes are conservative for the float kernel: pad by the clip tolerance
  // plus rounding at the scene's magnitude.
  const double pad = double(img.eps) + 4.0e-6 * double(rootAbs);
  size_t budget = npatch * kSubdMaxBoxesPerPatch;
  struct Pending { SubdRect r; double mn[3], mx[3]; };
  std::vector<Pending> stack;
  for (uint32_t p = 0; p < npatch; ++p) {
    const float* cp = sd.bezier.data() + size_t(p) * 48;
    stack.clear();
    Pending root{{0, 0, 0, 0}, {}, {}};
    CroppedBounds(cp, root.r, root.mn, root.mx);
    stack.push_back(root);
    while (!stack.empty()) {
      Pending cur = stack.back();
      stack.pop_back();
      // Leave room for one box per patch still to come.
      const bool mayGrow = budget > (npatch - p) + stack.size() + 1;
      Pending best[2];
      double bestArea = kSubdSplitGain * HalfArea(cur.mn, cur.mx);
      bool split = false;
      for (int dir = 0; dir < 2 && mayGrow; ++dir) {
        if ((dir == 0 ? cur.r.lu : cur.r.lv) >= uint32_t(kSubdMaxSplitLevel)) continue;
        Pending ch[2];
        for (int h = 0; h < 2; ++h) {
          ch[h].r = cur.r;
          if (dir == 0) { ch[h].r.lu += 1; ch[h].r.iu = cur.r.iu * 2 + uint32_t(h); }
          else { ch[h].r.lv += 1; ch[h].r.iv = cur.r.iv * 2 + uint32_t(h); }
          CroppedBounds(cp, ch[h].r, ch[h].mn, ch[h].mx);
        }
        const double area = HalfArea(ch[0].mn, ch[0].mx) + HalfArea(ch[1].mn, ch[1].mx);
        if (area < bestArea) {
          bestArea = area;
          best[0] = ch[0];
          best[1] = ch[1];
          split = true;
        }
      }
      if (split) {
        stack.push_back(best[1]);
        stack.push_back(best[0]);
        continue;
      }
      for (int c = 0; c < 3; ++c) aabbs.push_back(float(cur.mn[c] - pad));
      for (int c = 0; c < 3; ++c) aabbs.push_back(float(cur.mx[c] + pad));
      prims.push_back(p);
      prims.push_back(cur.r.code());
      if (budget > 0) --budget;
    }
  }
  if (img.num_nodes > 0) {
    struct Node { float bmin[3]; uint32_t idx; float bmax[3]; uint32_t count; };
    static_assert(sizeof(Node) == 32, "lrt_subd_node layout");
    const Node& n = static_cast<const Node*>(img.nodes)[0];
    for (int c = 0; c < 3; ++c)
      rootAbs = std::max({rootAbs, std::fabs(n.bmin[c]), std::fabs(n.bmax[c])});
  }

  // Face -> cage triangles (CSR over the mesh's triangle order).
  uint32_t nfaces = 0;
  for (uint32_t f : sd.triFace) nfaces = std::max(nfaces, f + 1);
  for (const DrawSubdPatchCPU& p : sd.patches) nfaces = std::max(nfaces, p.face + 1);
  std::vector<uint32_t> faceStart(nfaces + 1, 0), faceTris(ntri);
  for (uint32_t f : sd.triFace) ++faceStart[f + 1];
  for (uint32_t f = 0; f < nfaces; ++f) faceStart[f + 1] += faceStart[f];
  {
    std::vector<uint32_t> fill(faceStart.begin(), faceStart.end() - 1);
    for (size_t t = 0; t < ntri; ++t) faceTris[fill[sd.triFace[t]]++] = uint32_t(t);
  }

  std::vector<uint32_t> w(kSubdHeaderWords, 0);
  auto section = [&](uint32_t slot) { w[slot] = static_cast<uint32_t>(w.size()); };
  section(0);
  for (float f : sd.bezier) w.push_back(FloatBits(f));
  section(2);
  w.insert(w.end(), prims.begin(), prims.end());
  if (haveWcp) {
    section(3);
    const size_t base = w.size();
    w.resize(base + (npatch + 3) / 4, 0);
    for (size_t p = 0; p < npatch; ++p)
      w[base + p / 4] |= uint32_t(sd.transition[p]) << (8 * (p & 3));
  }
  section(4);
  for (const DrawSubdPatchCPU& p : sd.patches) {
    w.push_back(p.face);
    w.push_back(uint32_t(p.subface) | (uint32_t(p.corners) << 16));
    w.push_back(FloatBits(p.origin[0]));
    w.push_back(FloatBits(p.origin[1]));
    w.push_back(FloatBits(p.du[0]));
    w.push_back(FloatBits(p.du[1]));
    w.push_back(FloatBits(p.dv[0]));
    w.push_back(FloatBits(p.dv[1]));
  }
  section(5);
  w.insert(w.end(), faceStart.begin(), faceStart.end());
  section(6);
  w.insert(w.end(), faceTris.begin(), faceTris.end());
  section(7);
  w.insert(w.end(), sd.triSlots.begin(), sd.triSlots.end());
  section(1);
  w.insert(w.end(), sd.triFace.begin(), sd.triFace.end());
  // Face -> patches (CSR), for mapping a cage hit back to its patch.
  {
    std::vector<uint32_t> fps(nfaces + 1, 0), fp(npatch);
    for (const DrawSubdPatchCPU& p : sd.patches) ++fps[p.face + 1];
    for (uint32_t f = 0; f < nfaces; ++f) fps[f + 1] += fps[f];
    std::vector<uint32_t> fill(fps.begin(), fps.end() - 1);
    for (size_t p = 0; p < npatch; ++p) fp[fill[sd.patches[p].face]++] = uint32_t(p);
    section(16);
    w.insert(w.end(), fps.begin(), fps.end());
    section(17);
    w.insert(w.end(), fp.begin(), fp.end());
  }
  w[8] = FloatBits(img.eps);
  w[9] = FloatBits(img.eps_cone);
  w[10] = FloatBits(img.uv_margin);
  w[11] = static_cast<uint32_t>(img.max_clip_level);
  w[12] = FloatBits(rootAbs);
  w[13] = static_cast<uint32_t>(npatch);
  w[14] = nfaces;
  w[15] = static_cast<uint32_t>(ntri);
  lrt_subd_scene_free(scene);

  out->words = std::move(w);
  out->aabbs = std::move(aabbs);
  out->boxCount = static_cast<uint32_t>(prims.size() / 2);
  out->patchCount = npatch;
  if (out->boxCount == 0) {
    if (why) *why = "no patch boxes";
    return false;
  }
  return true;
}

bool BuildMovingWords(const float box[6], SubdWordsBuild* out) {
  *out = SubdWordsBuild{};
  out->words.assign(kSubdHeaderWords, 0);
  out->words[2] = kSubdHeaderWords;
  float mag = 0.0f;
  for (int a = 0; a < 6; ++a) mag = std::max(mag, std::fabs(box[a]));
  out->words[12] = FloatBits(mag);
  out->words[19] = kSubdKindMoving;
  out->words.insert(out->words.end(), {0u, 0u});
  out->aabbs.assign(box, box + 6);
  out->boxCount = 1;
  return true;
}

bool BuildRibbonWords(const DrawRibbonCPU& rb, size_t ntri, SubdWordsBuild* out,
                      std::string* why) {
  *out = SubdWordsBuild{};
  const size_t nseg = rb.segments();
  const size_t stride = rb.stride();
  if (nseg == 0 || rb.seg.size() != nseg * stride || nseg != ntri) {
    if (why)
      *why = std::to_string(nseg) + " ribbon segments for " + std::to_string(ntri) +
             " proxy triangles";
    return false;
  }
  std::vector<uint32_t> w(kSubdHeaderWords, 0);
  w[0] = static_cast<uint32_t>(w.size());
  for (float f : rb.seg) w.push_back(FloatBits(f));
  w[2] = static_cast<uint32_t>(w.size());
  out->aabbs.reserve(nseg * 6);
  // Rounding pads scale with the whole mesh, so find its magnitude first.
  float rootAbs = 0.0f;
  for (size_t k = 0; k < nseg; ++k)
    for (int c = 0; c < 9; ++c) rootAbs = std::max(rootAbs, std::fabs(rb.seg[k * stride + c]));
  for (size_t k = 0; k < nseg; ++k) {
    w.push_back(static_cast<uint32_t>(k));
    w.push_back(kRibbonPrimCode);
    const float* s = &rb.seg[k * stride];
    // Strip half-extent: the radius, or an oriented strip's bitangent length
    // (w(u) interpolates linearly, so its ends bound it).
    const float r = rb.oriented
        ? std::max(std::sqrt(s[9] * s[9] + s[10] * s[10] + s[11] * s[11]),
                   std::sqrt(s[12] * s[12] + s[13] * s[13] + s[14] * s[14]))
        : std::max(s[9], s[10]);
    float mn[3], mx[3];
    lrt_ribbon_bounds(s, s + 3, s + 6, r, rootAbs, mn, mx);
    out->aabbs.insert(out->aabbs.end(), mn, mn + 3);
    out->aabbs.insert(out->aabbs.end(), mx, mx + 3);
  }
  w[12] = FloatBits(rootAbs);
  w[13] = static_cast<uint32_t>(nseg);
  w[15] = static_cast<uint32_t>(ntri);
  w[19] = rb.oriented ? kSubdKindOrientedRibbon : kSubdKindRibbon;
  out->words = std::move(w);
  out->boxCount = static_cast<uint32_t>(nseg);
  out->patchCount = 0;
  return true;
}

}  // namespace lusdview
