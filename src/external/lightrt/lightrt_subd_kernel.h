/*
 * lightrt_subd_kernel.h -- ray / bicubic Bezier patch intersection by Bezier
 * clipping, plus BVH traversal over patches.
 *
 * Algorithm: T. Tejima, M. Fujita, T. Matsuoka, "Direct Ray Tracing of
 * Full-Featured Subdivision Surfaces with Bezier Clipping", JCGT 4(1), 2015
 * (Algorithm 1; reversal-invariant cropping, Fig. 6; conservative intersection
 * of transition patches, Sec. 3.4.3). This is an independent C11 rewrite of the
 * paper's method; the behaviour (thresholds, crop/clip order) follows the
 * paper's reference implementation.
 *
 * Portable kernel: plain C11 with float math only, no recursion, no dynamic
 * memory, fixed-size stacks. The same source is compiled for the CPU and, with
 * LRT_SUBD_FN defined to a device qualifier, for HIP and CUDA. The Vulkan
 * GLSL port (vk/shaders/subd_*.glsl) mirrors it statement by statement.
 *
 * Patch layout: 16 control points, xyz interleaved (48 floats); point (i, j)
 * is cp[(4*j + i) * 3], i along u, j along v.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_SUBD_KERNEL_H
#define LIGHTRT_SUBD_KERNEL_H

#ifndef LRT_SUBD_FN
#include <math.h>
#include <stdint.h>
#define LRT_SUBD_FN static inline
#endif

#ifndef LRT_SUBD_SQRTF
#define LRT_SUBD_SQRTF sqrtf
#endif

/* Clip-loop stack (one entry per pending (u,v) sub-range). Every split adds at
 * most one net entry per level, so max_level + 2 entries suffice; the cap
 * bounds max_level. */
#define LRT_SUBD_CLIP_STACK 40
#define LRT_SUBD_MAX_CLIP_LEVEL 32
#define LRT_SUBD_BVH_STACK 64

/* Bezier clipping starts after this many split levels (the reference's
 * isClip(): 2 * ceil(log2(degree + 1)) for cubic patches). */
#define LRT_SUBD_CLIP_START_LEVEL 4
/* A clip that keeps at least this fraction of the range splits instead. */
#define LRT_SUBD_SPLIT_RATIO 0.4f
/* Clipped ranges are widened by this much (in the sub-range's parameter). */
#define LRT_SUBD_UV_EPS (1.0f / 32.0f)

/* Transition-edge bits (same meaning as the reference failFlag/wcpFlag):
 * bit0 u == 0, bit1 u == 1, bit2 v == 0, bit3 v == 1. */
#define LRT_SUBD_EDGE_U0 1u
#define LRT_SUBD_EDGE_U1 2u
#define LRT_SUBD_EDGE_V0 4u
#define LRT_SUBD_EDGE_V1 8u

#ifndef LRT_SUBD_TRACE
#define LRT_SUBD_TRACE(e, what, a, b) ((void)0)
#endif

typedef struct lrt_subd_clip_params {
  float eps;        /* convergence extent (world units, ray space) */
  float uv_margin;  /* bilinear-root acceptance margin */
  int max_level;    /* clip iterations, <= LRT_SUBD_MAX_CLIP_LEVEL */
  int any_hit;      /* stop at the first hit */
  float margin;     /* minimum bound/hull margin (world rounding scale) */
} lrt_subd_clip_params;

typedef struct lrt_subd_clip_result {
  float t, u, v;
  int level;
  unsigned fail;    /* edge bits of ranges rejected at the domain border */
} lrt_subd_clip_result;

typedef struct lrt_subd_clip_entry {
  float u0, u1, v0, v1;
  int level;
  int dir; /* 0: clip in u, 1: clip in v */
} lrt_subd_clip_entry;

/* ---- Bezier curve / patch primitives ----------------------------------- */

/* Reversal-invariant crop of a cubic (4 points, xyz, point stride `stride`
 * floats) to [s, t]: r = blossoms (s,s,s), (s,s,t), (s,t,t), (t,t,t). Swapping
 * the curve direction (p0..p3 -> p3..p0, s,t -> 1-t,1-s) yields bitwise the
 * reversed result. `r` may alias `p`. */
LRT_SUBD_FN void lrt_subd_crop_curve(float *r, const float *p, int stride,
                                     float s, float t) {
  float T = 1.0f - s;
  float S = 1.0f - t;
  s = 1.0f - T;
  t = 1.0f - S;
  for (int c = 0; c < 3; ++c) {
    float p0 = p[0 * stride + c], p1 = p[1 * stride + c];
    float p2 = p[2 * stride + c], p3 = p[3 * stride + c];
    float r0 = (p0 * (T * T) * T + p3 * (s * s) * s) +
               (p1 * (s * T) * (3.0f * T) + p2 * (s * s) * (3.0f * T));
    float r1 = (p0 * (T * T) * S + p3 * (s * s) * t) +
               (p1 * T * (2.0f * (S * s) + T * t) +
                p2 * s * (2.0f * (t * T) + (s * S)));
    float r2 = (p3 * (t * t) * s + p0 * (S * S) * T) +
               (p2 * t * (2.0f * (s * S) + t * T) +
                p1 * S * (2.0f * (T * t) + (S * s)));
    float r3 = (p3 * (t * t) * t + p0 * (S * S) * S) +
               (p2 * (S * t) * (3.0f * t) + p1 * (S * S) * (3.0f * t));
    r[0 * stride + c] = r0;
    r[1 * stride + c] = r1;
    r[2 * stride + c] = r2;
    r[3 * stride + c] = r3;
  }
}

/* Crop a patch to [u0,u1] x [v0,v1] (rows along u first, then columns). */
LRT_SUBD_FN void lrt_subd_crop_patch(float out[48], const float in[48],
                                     float u0, float u1, float v0, float v1) {
  for (int k = 0; k < 48; ++k) out[k] = in[k];
  if (!(u0 == 0.0f && u1 == 1.0f))
    for (int j = 0; j < 4; ++j) lrt_subd_crop_curve(&out[j * 12], &out[j * 12], 3, u0, u1);
  if (!(v0 == 0.0f && v1 == 1.0f))
    for (int i = 0; i < 4; ++i) lrt_subd_crop_curve(&out[i * 3], &out[i * 3], 12, v0, v1);
}

/* Cubic Bernstein basis and derivative at t. */
LRT_SUBD_FN void lrt_subd_basis(float t, float b[4], float d[4]) {
  float s = 1.0f - t;
  b[0] = s * s * s;
  b[1] = 3.0f * t * s * s;
  b[2] = 3.0f * t * t * s;
  b[3] = t * t * t;
  d[0] = -3.0f * s * s;
  d[1] = 3.0f * s * s - 6.0f * t * s;
  d[2] = 6.0f * t * s - 3.0f * t * t;
  d[3] = 3.0f * t * t;
}

/* Position and partial derivatives of a patch at (u, v). Any output may be
 * null. */
LRT_SUBD_FN void lrt_subd_eval(const float cp[48], float u, float v, float P[3],
                               float dPdu[3], float dPdv[3]) {
  float bu[4], du[4], bv[4], dv[4];
  lrt_subd_basis(u, bu, du);
  lrt_subd_basis(v, bv, dv);
  float p[3] = {0, 0, 0}, pu[3] = {0, 0, 0}, pv[3] = {0, 0, 0};
  for (int j = 0; j < 4; ++j) {
    for (int i = 0; i < 4; ++i) {
      const float *q = &cp[(4 * j + i) * 3];
      float w = bu[i] * bv[j], wu = du[i] * bv[j], wv = bu[i] * dv[j];
      for (int c = 0; c < 3; ++c) {
        p[c] += w * q[c];
        pu[c] += wu * q[c];
        pv[c] += wv * q[c];
      }
    }
  }
  for (int c = 0; c < 3; ++c) {
    if (P) P[c] = p[c];
    if (dPdu) dPdu[c] = pu[c];
    if (dPdv) dPdv[c] = pv[c];
  }
}

/* Unit geometric normal dPdu x dPdv; falls back to nearby parameters at
 * degenerate points (collapsed patch corners). */
LRT_SUBD_FN void lrt_subd_normal(const float cp[48], float u, float v, float n[3]) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    float du[3], dv[3];
    lrt_subd_eval(cp, u, v, 0, du, dv);
    float x = du[1] * dv[2] - du[2] * dv[1];
    float y = du[2] * dv[0] - du[0] * dv[2];
    float z = du[0] * dv[1] - du[1] * dv[0];
    float l2 = x * x + y * y + z * z;
    if (l2 > 1e-30f) {
      float il = 1.0f / LRT_SUBD_SQRTF(l2);
      n[0] = x * il;
      n[1] = y * il;
      n[2] = z * il;
      return;
    }
    u = 0.5f + (u - 0.5f) * 0.9f;
    v = 0.5f + (v - 0.5f) * 0.9f;
  }
  n[0] = 0.0f;
  n[1] = 0.0f;
  n[2] = 1.0f;
}

/* Orthonormal ray frame (reference getZAlign): rows x, y, z with z = d. */
LRT_SUBD_FN void lrt_subd_ray_frame(const float d[3], float m[9]) {
  int plane = 0;
  if (fabsf(d[1]) < fabsf(d[plane])) plane = 1;
  if (fabsf(d[2]) < fabsf(d[plane])) plane = 2;
  float x[3] = {plane == 0 ? 1.0f : 0.0f, plane == 1 ? 1.0f : 0.0f,
                plane == 2 ? 1.0f : 0.0f};
  float y[3] = {d[1] * x[2] - d[2] * x[1], d[2] * x[0] - d[0] * x[2],
                d[0] * x[1] - d[1] * x[0]};
  float il = 1.0f / LRT_SUBD_SQRTF(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]);
  y[0] *= il;
  y[1] *= il;
  y[2] *= il;
  x[0] = y[1] * d[2] - y[2] * d[1];
  x[1] = y[2] * d[0] - y[0] * d[2];
  x[2] = y[0] * d[1] - y[1] * d[0];
  m[0] = x[0]; m[1] = x[1]; m[2] = x[2];
  m[3] = y[0]; m[4] = y[1]; m[5] = y[2];
  m[6] = d[0]; m[7] = d[1]; m[8] = d[2];
}

/* World patch -> ray space (origin at org, +z along unit d). */
LRT_SUBD_FN void lrt_subd_to_ray_space(float out[48], const float cp[48],
                                       const float org[3], const float m[9]) {
  for (int k = 0; k < 16; ++k) {
    float x = cp[3 * k] - org[0], y = cp[3 * k + 1] - org[1],
          z = cp[3 * k + 2] - org[2];
    out[3 * k + 0] = m[0] * x + m[1] * y + m[2] * z;
    out[3 * k + 1] = m[3] * x + m[4] * y + m[5] * z;
    out[3 * k + 2] = m[6] * x + m[7] * y + m[8] * z;
  }
}

LRT_SUBD_FN void lrt_subd_minmax(const float p[48], float mn[3], float mx[3],
                                 float margin) {
  for (int c = 0; c < 3; ++c) {
    mn[c] = p[c];
    mx[c] = p[c];
  }
  for (int k = 1; k < 16; ++k) {
    for (int c = 0; c < 3; ++c) {
      float q = p[3 * k + c];
      mn[c] = q < mn[c] ? q : mn[c];
      mx[c] = q > mx[c] ? q : mx[c];
    }
  }
  for (int c = 0; c < 3; ++c) {
    mn[c] -= margin;
    mx[c] += margin;
  }
}

/* ---- Bezier clipping ----------------------------------------------------- */

/* Rotate xy so `dx` (xy) lies on +x (reference matrix3t(dx)); only y of the
 * result is needed for the clip range, x/y extents for convergence. */
LRT_SUBD_FN void lrt_subd_rotate_xy(float out[48], const float p[48], float dx,
                                    float dy) {
  float l2 = dx * dx + dy * dy;
  float cx = 1.0f, cy = 0.0f;
  if (l2 > 1e-36f) {
    float il = 1.0f / LRT_SUBD_SQRTF(l2);
    cx = dx * il;
    cy = dy * il;
  }
  for (int k = 0; k < 16; ++k) {
    float x = p[3 * k], y = p[3 * k + 1];
    out[3 * k + 0] = cx * x + cy * y;
    out[3 * k + 1] = -cy * x + cx * y;
    out[3 * k + 2] = p[3 * k + 2];
  }
}

/* Range where the convex hull of the control polygon (x_i = i/3, y_i) meets
 * y = 0. The hull's intersection with the axis is the convex hull of the
 * axis crossings of all segments joining points on opposite sides (plus the
 * points on the axis), so it is [min, max] of those: exact, and never
 * misses a root (formal/LightRT/Subd/Bezier.lean clip_*_sound). (The
 * reference's scanConvex/xCheck walk can pick a non-hull edge and return a
 * range that excludes the root; tests/subd_lean_vectors.txt has such cases.)
 * Returns 0 when no point is on or across the axis. */
LRT_SUBD_FN int lrt_subd_hull_range(const float y[4], float rng[2]) {
  const float x[4] = {0.0f, 1.0f / 3.0f, 2.0f / 3.0f, 1.0f};
  float t0 = 2.0f, t1 = -1.0f;
  for (int i = 0; i < 4; ++i) {
    if (y[i] == 0.0f) {
      t0 = x[i] < t0 ? x[i] : t0;
      t1 = x[i] > t1 ? x[i] : t1;
    }
    for (int j = i + 1; j < 4; ++j) {
      if ((y[i] < 0.0f && y[j] > 0.0f) || (y[i] > 0.0f && y[j] < 0.0f)) {
        float r = y[i] / (y[i] - y[j]); /* in (0, 1) */
        float c = x[i] + (x[j] - x[i]) * r;
        t0 = c < t0 ? c : t0;
        t1 = c > t1 ? c : t1;
      }
    }
  }
  if (t0 > t1) return 0;
  rng[0] = t0;
  rng[1] = t1;
  return 1;
}

/* Clip range in u (dir 0) or v (dir 1) from the rotated patch's y. Every
 * curve along the clip direction must cross, else no clip (returns 0). */
LRT_SUBD_FN int lrt_subd_clip_range(const float tp[48], int dir, float tol,
                                     float out[2]) {
  float t0 = 1.0f, t1 = 0.0f;
  for (int a = 0; a < 4; ++a) {
    float y[4], ylo[4], yhi[4], rng[2];
    int inside = 1;
    for (int b = 0; b < 4; ++b) {
      int i = dir == 0 ? b : a;
      int j = dir == 0 ? a : b;
      y[b] = tp[(4 * j + i) * 3 + 1];
      ylo[b] = y[b] + tol;
      yhi[b] = y[b] - tol;
      if (fabsf(y[b]) > tol) inside = 0;
    }
    /* Parameter range where the control polygon's hull meets the band
     * |y| <= tol (tol = the rounding margin): the union of the crossings of
     * its two border lines. A root a rounding error beyond the domain edge
     * then still clips (the reference's zero line would see no crossing and
     * fall back to halving, which converges only linearly at patch edges). */
    int got = 0;
    float r0 = 1.0f, r1 = 0.0f;
    if (lrt_subd_hull_range(ylo, rng)) {
      r0 = rng[0] < r0 ? rng[0] : r0;
      r1 = rng[1] > r1 ? rng[1] : r1;
      got = 1;
    }
    if (lrt_subd_hull_range(yhi, rng)) {
      r0 = rng[0] < r0 ? rng[0] : r0;
      r1 = rng[1] > r1 ? rng[1] : r1;
      got = 1;
    }
    if (inside) {
      r0 = 0.0f;
      r1 = 1.0f;
      got = 1;
    } else if (got) {
      /* an end inside the band belongs to the range */
      if (fabsf(y[0]) <= tol) r0 = 0.0f;
      if (fabsf(y[3]) <= tol) r1 = 1.0f;
    } else {
      /* entirely beyond one border: either rejected by the bounds test or
       * both borders were missed by a hull spanning the band; no clip */
      if (fabsf(y[0]) <= tol || fabsf(y[3]) <= tol) {
        r0 = fabsf(y[0]) <= tol ? 0.0f : 1.0f;
        r1 = fabsf(y[3]) <= tol ? 1.0f : 0.0f;
        if (r0 > r1) return 0;
        got = 1;
      } else {
        return 0;
      }
    }
    t0 = r0 < t0 ? r0 : t0;
    t1 = r1 > t1 ? r1 : t1;
  }
  out[0] = t0;
  out[1] = t1;
  return 1;
}

LRT_SUBD_FN float lrt_subd_lerp(float a, float b, float u) {
  float t = 1.0f - (1.0f - u);
  float s = 1.0f - t;
  return s * a + t * b;
}

/* Ray (ray space: origin, +z) vs bilinear patch p00 p10 p01 p11. Returns 1
 * with the (clamped) root of smallest acceptable z in [zmin, zmax]. */
LRT_SUBD_FN int lrt_subd_bilinear(const float *p00, const float *p10,
                                  const float *p01, const float *p11, float zmin,
                                  float zmax, float margin, float *t, float *u,
                                  float *v) {
  float a[3], b[3], c[3], d[3];
  for (int k = 0; k < 3; ++k) {
    a[k] = p11[k] - p10[k] - p01[k] + p00[k];
    b[k] = p10[k] - p00[k];
    c[k] = p01[k] - p00[k];
    d[k] = p00[k];
  }
  /* x(u,v) = y(u,v) = 0; eliminate u -> F1 v^2 + F2 v + F3 = 0 */
  float A1 = a[0], B1 = b[0], C1 = c[0], D1 = d[0];
  float A2 = a[1], B2 = b[1], C2 = c[1], D2 = d[1];
  float F1 = A2 * C1 - A1 * C2;
  float F2 = A2 * D1 - A1 * D2 + B2 * C1 - B1 * C2;
  float F3 = B2 * D1 - B1 * D2;
  float root[2];
  int nroot = 0;
  if (fabsf(F1) <= 1.175494351e-38f) {
    if (fabsf(F2) <= 1.175494351e-38f) return 0;
    root[nroot++] = -F3 / F2;
  } else {
    float D = F2 * F2 - 4.0f * F1 * F3;
    if (D < 0.0f) return 0;
    if (D == 0.0f) {
      root[nroot++] = -0.5f * F2 / F1;
    } else {
      /* stable form */
      float q = -0.5f * (F2 + (F2 >= 0.0f ? LRT_SUBD_SQRTF(D) : -LRT_SUBD_SQRTF(D)));
      root[nroot++] = q / F1;
      if (q != 0.0f) root[nroot++] = F3 / q;
    }
  }
  int hit = 0;
  for (int r = 0; r < nroot; ++r) {
    float vv = root[r];
    if (!(vv >= -margin && vv <= 1.0f + margin)) continue;
    vv = vv < 0.0f ? 0.0f : (vv > 1.0f ? 1.0f : vv);
    /* u from the better-conditioned equation */
    float aa = vv * A2 + B2;
    float bb = vv * (A2 - A1) + B2 - B1;
    float uu;
    if (fabsf(bb) >= fabsf(aa)) {
      if (bb == 0.0f) continue;
      uu = (vv * (C1 - C2) + D1 - D2) / bb;
    } else {
      uu = (-vv * C2 - D2) / aa;
    }
    if (!(uu >= -margin && uu <= 1.0f + margin)) continue;
    uu = uu < 0.0f ? 0.0f : (uu > 1.0f ? 1.0f : uu);
    float tt = (uu * vv) * a[2] + uu * b[2] + vv * c[2] + d[2];
    if (zmin <= tt && tt <= zmax) {
      *t = tt;
      *u = uu;
      *v = vv;
      zmax = tt;
      hit = 1;
    }
  }
  return hit;
}

LRT_SUBD_FN unsigned lrt_subd_edge_bits(float u0, float u1, float v0, float v1) {
  return (u0 == 0.0f ? LRT_SUBD_EDGE_U0 : 0u) | (u1 == 1.0f ? LRT_SUBD_EDGE_U1 : 0u) |
         (v0 == 0.0f ? LRT_SUBD_EDGE_V0 : 0u) | (v1 == 1.0f ? LRT_SUBD_EDGE_V1 : 0u);
}

/* Converged sub-patch: intersect its control net as 3x3 bilinear patches
 * (reference testBezierClipL), then re-evaluate z on the cubic. */
LRT_SUBD_FN int lrt_subd_leaf(const float mp[48], float u0, float u1, float v0,
                              float v1, float zmin, float zmax,
                              const lrt_subd_clip_params *prm, int level,
                              lrt_subd_clip_result *res) {
  int hit = 0;
  float bu = 0.0f, bv = 0.0f;
  const float third = 1.0f / 3.0f;
  for (int j = 0; j < 3; ++j) {
    for (int i = 0; i < 3; ++i) {
      float t, u, v;
      if (lrt_subd_bilinear(&mp[(4 * j + i) * 3], &mp[(4 * j + i + 1) * 3],
                            &mp[(4 * (j + 1) + i) * 3],
                            &mp[(4 * (j + 1) + i + 1) * 3], zmin, zmax,
                            prm->uv_margin, &t, &u, &v)) {
        bu = lrt_subd_lerp(i * third, (i + 1) * third, u);
        bv = lrt_subd_lerp(j * third, (j + 1) * third, v);
        zmax = t;
        hit = 1;
      }
    }
  }
  if (!hit) {
    res->fail |= lrt_subd_edge_bits(u0, u1, v0, v1);
    return 0;
  }
  float P[3];
  lrt_subd_eval(mp, bu, bv, P, 0, 0);
  res->t = P[2];
  res->u = lrt_subd_lerp(u0, u1, bu);
  res->v = lrt_subd_lerp(v0, v1, bv);
  res->level = level;
  return 1;
}

/* Bezier clipping of a ray-space patch (ray = +z from the origin) within
 * [zmin, zmax]. Closest hit (or any hit) in res; returns 1 on hit. res->fail
 * accumulates edge bits of rejected border ranges. */
LRT_SUBD_FN int lrt_subd_clip(const float rp[48], float zmin, float zmax,
                              const lrt_subd_clip_params *prm,
                              lrt_subd_clip_result *res) {
  float mn[3], mx[3];
  /* Bound margin: the reference's eps * 1e-3, but never below the float
   * rounding of cropping/rotating the ray-space patch (~2^-18 of its largest
   * x/y coordinate), else two patches sharing an edge can both reject a ray
   * through that edge (a numerical crack). */
  float m_eps = prm->eps * 1e-3f;
  {
    float s = 0.0f;
    for (int k = 0; k < 16; ++k) {
      float ax = fabsf(rp[3 * k]), ay = fabsf(rp[3 * k + 1]);
      s = ax > s ? ax : s;
      s = ay > s ? ay : s;
    }
    s *= 3.814697265625e-06f; /* 2^-18 */
    m_eps = s > m_eps ? s : m_eps;
    m_eps = prm->margin > m_eps ? prm->margin : m_eps;
  }
  lrt_subd_minmax(rp, mn, mx, m_eps);
  /* converged extent: eps, but not below what the margins can resolve */
  float conv = prm->eps + 2.0f * m_eps;
  if (0.0f < mn[0] || mx[0] < 0.0f || 0.0f < mn[1] || mx[1] < 0.0f ||
      mx[2] < zmin || zmax < mn[2])
    return 0;

  int max_level = prm->max_level;
  if (max_level > LRT_SUBD_MAX_CLIP_LEVEL) max_level = LRT_SUBD_MAX_CLIP_LEVEL;
  if (max_level < 1) max_level = 1;

  lrt_subd_clip_entry st[LRT_SUBD_CLIP_STACK];
  int sp = 0;
  st[sp].u0 = 0.0f; st[sp].u1 = 1.0f; st[sp].v0 = 0.0f; st[sp].v1 = 1.0f;
  st[sp].level = 0; st[sp].dir = 0;
  sp++;
  int hit = 0;
  float mp[48], tp[48];
  while (sp > 0) {
    lrt_subd_clip_entry e = st[--sp];
    lrt_subd_crop_patch(mp, rp, e.u0, e.u1, e.v0, e.v1);
    if (e.dir == 0) {
      /* rotate so the v direction lies on x: y measures the u crossing */
      float lx = (mp[12 * 3 + 0] - mp[0]) + (mp[15 * 3 + 0] - mp[3 * 3 + 0]);
      float ly = (mp[12 * 3 + 1] - mp[1]) + (mp[15 * 3 + 1] - mp[3 * 3 + 1]);
      lrt_subd_rotate_xy(tp, mp, lx, ly);
    } else {
      float lx = (mp[3 * 3 + 0] - mp[0]) + (mp[15 * 3 + 0] - mp[12 * 3 + 0]);
      float ly = (mp[3 * 3 + 1] - mp[1]) + (mp[15 * 3 + 1] - mp[12 * 3 + 1]);
      lrt_subd_rotate_xy(tp, mp, lx, ly);
    }
    lrt_subd_minmax(tp, mn, mx, m_eps);
    if (0.0f < mn[0] || mx[0] < 0.0f || 0.0f < mn[1] || mx[1] < 0.0f ||
        mx[2] < zmin || zmax < mn[2]) {
      LRT_SUBD_TRACE(e, "reject", mn, mx);
      res->fail |= lrt_subd_edge_bits(e.u0, e.u1, e.v0, e.v1);
      continue;
    }
    int clip_ok = e.level >= LRT_SUBD_CLIP_START_LEVEL;
    if (clip_ok && ((mx[0] - mn[0] <= conv && mx[1] - mn[1] <= conv) ||
                    e.level >= max_level)) {
      LRT_SUBD_TRACE(e, "leaf", mn, mx);
      if (lrt_subd_leaf(mp, e.u0, e.u1, e.v0, e.v1, zmin, zmax, prm, e.level,
                        res)) {
        LRT_SUBD_TRACE(e, "leaf-hit", mn, mx);
        zmax = res->t;
        hit = 1;
        if (prm->any_hit) return 1;
      }
      continue;
    }
    float tt0 = 0.0f, tt1 = 1.0f, tw = 1.0f;
    if (clip_ok) {
      float rng[2];
      if (lrt_subd_clip_range(tp, e.dir, 0.25f * m_eps, rng)) {
        tt0 = rng[0];
        tt1 = rng[1];
        tw = tt1 - tt0;
      }
    }
    int ndir = e.dir ^ 1;
    if (sp + 2 > LRT_SUBD_CLIP_STACK) continue; /* cannot happen for max_level <= 32 */
    if (tw >= LRT_SUBD_SPLIT_RATIO) {
      lrt_subd_clip_entry a = e, b = e;
      a.level = b.level = e.level + 1;
      a.dir = b.dir = ndir;
      if (e.dir == 0) {
        float um = (e.u0 + e.u1) * 0.5f;
        um = 1.0f - (1.0f - um);
        a.u1 = um;
        b.u0 = um;
      } else {
        float vm = (e.v0 + e.v1) * 0.5f;
        vm = 1.0f - (1.0f - vm);
        a.v1 = vm;
        b.v0 = vm;
      }
      /* visit the half nearer the ray first (second pushed, popped first) */
      float za = 0.0f, zb = 0.0f;
      if (e.dir == 0) {
        za = mp[(4 * 1 + 0) * 3 + 2] + mp[(4 * 2 + 1) * 3 + 2];
        zb = mp[(4 * 1 + 3) * 3 + 2] + mp[(4 * 2 + 2) * 3 + 2];
      } else {
        za = mp[(4 * 0 + 1) * 3 + 2] + mp[(4 * 1 + 2) * 3 + 2];
        zb = mp[(4 * 3 + 1) * 3 + 2] + mp[(4 * 2 + 2) * 3 + 2];
      }
      if (za <= zb) {
        st[sp++] = b;
        st[sp++] = a;
      } else {
        st[sp++] = a;
        st[sp++] = b;
      }
    } else {
      tt0 = tt0 - LRT_SUBD_UV_EPS;
      tt1 = tt1 + LRT_SUBD_UV_EPS;
      tt0 = tt0 < 0.0f ? 0.0f : tt0;
      tt1 = tt1 > 1.0f ? 1.0f : tt1;
      lrt_subd_clip_entry a = e;
      a.level = e.level + 1;
      a.dir = ndir;
      if (e.dir == 0) {
        a.u0 = lrt_subd_lerp(e.u0, e.u1, tt0);
        a.u1 = lrt_subd_lerp(e.u0, e.u1, tt1);
      } else {
        a.v0 = lrt_subd_lerp(e.v0, e.v1, tt0);
        a.v1 = lrt_subd_lerp(e.v0, e.v1, tt1);
      }
      st[sp++] = a;
    }
  }
  return hit;
}

/* Full patch test: Bezier clipping, then -- when a range was rejected on a
 * transition edge (`wcp` bits) -- the conservative retry on the four
 * half-domain sub-patches (paper Sec. 3.4.3). rp is the ray-space patch;
 * u, v are in the patch's own domain. */
LRT_SUBD_FN int lrt_subd_patch_intersect(const float rp[48], unsigned wcp,
                                         float zmin, float zmax,
                                         const lrt_subd_clip_params *prm,
                                         lrt_subd_clip_result *out) {
  lrt_subd_clip_result r;
  r.t = zmax; r.u = 0.0f; r.v = 0.0f; r.level = 0; r.fail = 0u;
  int hit = lrt_subd_clip(rp, zmin, zmax, prm, &r);
  if (hit) {
    *out = r;
    zmax = r.t;
    if (prm->any_hit) return 1;
  }
  if (!(r.fail & wcp)) return hit;
  float child[48];
  for (int q = 0; q < 4; ++q) {
    float ou = (q & 2) ? 0.5f : 0.0f;
    float ov = (q & 1) ? 0.5f : 0.0f;
    lrt_subd_crop_patch(child, rp, ou, ou + 0.5f, ov, ov + 0.5f);
    lrt_subd_clip_result c;
    c.t = zmax; c.u = 0.0f; c.v = 0.0f; c.level = 0; c.fail = 0u;
    if (lrt_subd_clip(child, zmin, zmax, prm, &c)) {
      zmax = c.t;
      out->t = c.t;
      out->u = c.u * 0.5f + ou;
      out->v = c.v * 0.5f + ov;
      out->level = c.level;
      hit = 1;
      if (prm->any_hit) return 1;
    }
  }
  return hit;
}

/* ---- BVH over patches ---------------------------------------------------- */

/* 32-byte node; count == 0: inner node whose children are the sibling pair
 * `idx`, `idx + 1`; otherwise a leaf with `count` primitive refs starting at
 * `idx`. */
typedef struct lrt_subd_node {
  float bmin[3];
  uint32_t idx;
  float bmax[3];
  uint32_t count;
} lrt_subd_node;

LRT_SUBD_FN int lrt_subd_slab(const lrt_subd_node *n, const float org[3],
                              const float inv[3], float tmin, float tmax,
                              float *tnear) {
  for (int c = 0; c < 3; ++c) {
    float t0 = (n->bmin[c] - org[c]) * inv[c];
    float t1 = (n->bmax[c] - org[c]) * inv[c];
    float lo = t0 < t1 ? t0 : t1;
    float hi = t0 < t1 ? t1 : t0;
    /* NaN (0 * inf) on a slab plane: treat as unbounded */
    if (lo == lo) tmin = lo > tmin ? lo : tmin;
    if (hi == hi) tmax = hi < tmax ? hi : tmax;
  }
  /* conservative growth so grazing rays on box faces are kept */
  tmax *= 1.0000004f;
  *tnear = tmin;
  return tmin <= tmax;
}

typedef struct lrt_subd_trace_result {
  float t, u, v;
  uint32_t patch;
  int level;
} lrt_subd_trace_result;

/* Closest (or any) hit over the BVH. `dir` need not be unit; t is in units of
 * dir. eps0/eps_cone: convergence extent eps(t) = eps0 + eps_cone * t_box,
 * with t_box the patch-box entry distance (world units along the unit ray). */
LRT_SUBD_FN int lrt_subd_trace(const lrt_subd_node *nodes, const uint32_t *refs,
                               const float *patches, const uint8_t *wcp,
                               const float org[3], const float dir[3], float tmin,
                               float tmax, float eps0, float eps_cone,
                               float uv_margin, int max_level, int any_hit,
                               lrt_subd_trace_result *out) {
  float len = LRT_SUBD_SQRTF(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
  if (!(len > 0.0f)) return 0;
  float il = 1.0f / len;
  float d[3] = {dir[0] * il, dir[1] * il, dir[2] * il};
  float inv[3] = {1.0f / d[0], 1.0f / d[1], 1.0f / d[2]};
  float m[9];
  lrt_subd_ray_frame(d, m);
  /* work in unit-ray distance */
  float zmin = tmin * len;
  float zmax = tmax * len;
  lrt_subd_clip_params prm;
  /* Patch control points carry float rounding relative to the world
   * coordinate magnitude (they come out of subdivision in binary32), and the
   * ray-space transform adds rounding relative to |org|: adjacent patches can
   * disagree on a shared edge by that much, so bounds and hull bands are
   * widened to it (2^-19 ~ 16 ulp). */
  {
    float a = 0.0f;
    for (int c = 0; c < 3; ++c) {
      float x = fabsf(nodes[0].bmin[c]);
      float y = fabsf(nodes[0].bmax[c]);
      float z = fabsf(org[c]);
      a = x > a ? x : a;
      a = y > a ? y : a;
      a = z > a ? z : a;
    }
    prm.margin = a * 1.9073486328125e-06f;
  }
  prm.uv_margin = uv_margin;
  prm.max_level = max_level;
  prm.any_hit = any_hit;
  uint32_t stack[LRT_SUBD_BVH_STACK];
  int sp = 0;
  stack[sp++] = 0;
  int hit = 0;
  float rp[48];
  while (sp > 0) {
    const lrt_subd_node *n = &nodes[stack[--sp]];
    float tn;
    if (!lrt_subd_slab(n, org, inv, zmin, zmax, &tn)) continue;
    if (n->count == 0) {
      uint32_t l = n->idx, r = n->idx + 1u;
      float tl, tr;
      int hl = lrt_subd_slab(&nodes[l], org, inv, zmin, zmax, &tl);
      int hr = lrt_subd_slab(&nodes[r], org, inv, zmin, zmax, &tr);
      if (sp + 2 > LRT_SUBD_BVH_STACK) continue; /* depth is capped at build */
      if (hl && hr) {
        if (tl <= tr) { stack[sp++] = r; stack[sp++] = l; }
        else { stack[sp++] = l; stack[sp++] = r; }
      } else if (hl) {
        stack[sp++] = l;
      } else if (hr) {
        stack[sp++] = r;
      }
      continue;
    }
    for (uint32_t k = 0; k < n->count; ++k) {
      uint32_t pid = refs[n->idx + k];
      const float *cp = &patches[(size_t)pid * 48];
      lrt_subd_to_ray_space(rp, cp, org, m);
      float pmn[3], pmx[3];
      lrt_subd_minmax(rp, pmn, pmx, 0.0f);
      float tz = pmn[2] > zmin ? pmn[2] : zmin;
      prm.eps = eps0 + eps_cone * (tz > 0.0f ? tz : 0.0f);
      lrt_subd_clip_result r;
      if (lrt_subd_patch_intersect(rp, wcp ? wcp[pid] : 0u, zmin, zmax, &prm, &r)) {
        zmax = r.t;
        out->t = r.t * il;
        out->u = r.u;
        out->v = r.v;
        out->patch = pid;
        out->level = r.level;
        hit = 1;
        if (any_hit) return 1;
      }
    }
  }
  return hit;
}

#endif /* LIGHTRT_SUBD_KERNEL_H */
