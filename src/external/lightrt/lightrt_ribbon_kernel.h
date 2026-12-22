/* LightRT quadratic ribbon intersectors, shared by the CPU, CUDA and HIP.
 *
 *   lrt_ribbon_tube_hit   round tube around C(u) = (1-u)^2 p0 + 2u(1-u) p1 +
 *                         u^2 p2 with radius r(u) = r0 + u (r1 - r0): the points
 *                         P with (P - C(w)).C'(w) = 0 and |P - C(w)| = r(w),
 *                         closed by the spheres at both ends.
 *   lrt_ribbon_strip_hit  flat strip C(u) + v w(u), v in [-1, 1], w linear.
 *   *_normal              surface normal at a hit from (P, u) alone, so a
 *                         renderer only has to store u.
 *   *_bounds              conservative boxes of a segment.
 *
 * Plain C with float[3] vectors. A GPU program defines LRT_RIBBON_FN (e.g.
 * "__device__ static inline") before including this header; GLSL ports mirror
 * it. No assumption on ray direction length: t is in units of dir. */
#ifndef LIGHTRT_RIBBON_KERNEL_H_
#define LIGHTRT_RIBBON_KERNEL_H_

#ifndef LRT_RIBBON_FN
#include <math.h>
#define LRT_RIBBON_FN static inline
#endif

LRT_RIBBON_FN float lrt_rib_dot(const float *a, const float *b) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
LRT_RIBBON_FN void lrt_rib_cross(float *o, const float *a, const float *b) {
  o[0] = a[1] * b[2] - a[2] * b[1];
  o[1] = a[2] * b[0] - a[0] * b[2];
  o[2] = a[0] * b[1] - a[1] * b[0];
}

/* Smallest accepted t for a ray of direction length `len` in a scene of
 * magnitude `mag` (largest |coordinate| of the ray origin and the segments):
 * 1e-4 at unit scale, proportional below it, and above the rounding error of a
 * hit point in large scenes. */
LRT_RIBBON_FN float lrt_ribbon_tmin(float mag, float len) {
  float a = 1e-4f * (mag < 1.0f ? mag : 1.0f), b = 4e-6f * mag;
  return (a > b ? a : b) / len;
}

LRT_RIBBON_FN float lrt_rib_poly3(const float *c, float u) {
  return ((c[3] * u + c[2]) * u + c[1]) * u + c[0];
}

/* Degree after dropping leading coefficients that are rounding noise. */
LRT_RIBBON_FN int lrt_rib_trim(const float *c, int deg) {
  while (deg > 0) {
    float s = 0.0f;
    for (int j = 0; j < deg; ++j) s += fabsf(c[j]);
    if (fabsf(c[deg]) > 1e-7f * s) break;
    --deg;
  }
  return deg;
}

/* Ascending roots in [0, 1] of c0 + c1 u + c2 u^2 (deg already trimmed). */
LRT_RIBBON_FN int lrt_rib_roots2(const float *c, int deg, float *roots) {
  if (deg <= 0) return 0;
  if (deg == 1) {
    const float x = -c[0] / c[1];
    if (!(x >= 0.0f && x <= 1.0f)) return 0;
    roots[0] = x;
    return 1;
  }
  const float disc = c[1] * c[1] - 4.0f * c[2] * c[0];
  if (!(disc >= 0.0f)) return 0;
  const float sq = sqrtf(disc);
  const float q = -0.5f * (c[1] + (c[1] < 0.0f ? -sq : sq));
  float r0, r1;
  if (q != 0.0f) {
    r0 = q / c[2];
    r1 = c[0] / q;
  } else {
    r0 = r1 = 0.0f; /* c1 = 0 and c0 = 0 */
  }
  if (r0 > r1) {
    const float tm = r0;
    r0 = r1;
    r1 = tm;
  }
  int n = 0;
  if (r0 >= 0.0f && r0 <= 1.0f) roots[n++] = r0;
  if (r1 >= 0.0f && r1 <= 1.0f && (n == 0 || r1 - roots[n - 1] > 1e-6f)) roots[n++] = r1;
  return n;
}

/* Ascending roots in [0, 1] of the cubic c (up to 3). Scale invariant: the
 * coefficients are normalized first. Bisection-safeguarded Newton between the
 * critical points. */
LRT_RIBBON_FN int lrt_rib_roots3(const float *cin, float *roots) {
  float scl = 0.0f, c[4];
  for (int j = 0; j < 4; ++j) scl = fabsf(cin[j]) > scl ? fabsf(cin[j]) : scl;
  if (!(scl > 0.0f)) return 0;
  for (int j = 0; j < 4; ++j) c[j] = cin[j] / scl;
  const int deg = lrt_rib_trim(c, 3);
  if (deg <= 2) return lrt_rib_roots2(c, deg, roots);
  const float dc[3] = {c[1], 2.0f * c[2], 3.0f * c[3]};
  float crit[2];
  const int ncrit = lrt_rib_roots2(dc, lrt_rib_trim(dc, 2), crit);
  int n = 0;
  float a = 0.0f;
  for (int i = 0; i <= ncrit && n < 3; ++i) {
    const float b = (i == ncrit) ? 1.0f : crit[i];
    if (!(b > a)) continue;
    const float fa = lrt_rib_poly3(c, a), fb = lrt_rib_poly3(c, b);
    if (fa == 0.0f) {
      roots[n++] = a;
    } else if (fa * fb <= 0.0f) {
      float lo = a, hi = b, x = 0.5f * (a + b);
      for (int it = 0; it < 24; ++it) {
        const float f = lrt_rib_poly3(c, x);
        const float df = (dc[2] * x + dc[1]) * x + dc[0];
        if (f == 0.0f) break;
        if ((f < 0.0f) == (fa < 0.0f)) lo = x; else hi = x;
        float xn = lo;
        if (df != 0.0f) xn = x - f / df;
        if (!(xn > lo && xn < hi)) xn = 0.5f * (lo + hi);
        const float dx = fabsf(xn - x);
        x = xn;
        if (dx <= 1e-7f || hi - lo <= 1e-7f) break;
      }
      roots[n++] = x;
    }
    if (i == ncrit && fb == 0.0f && n < 3) roots[n++] = b;
    a = b;
  }
  int m = 0;
  for (int i = 0; i < n; ++i) {
    if (m > 0 && roots[i] - roots[m - 1] <= 1e-6f) continue;
    roots[m++] = roots[i];
  }
  return m;
}

/* All four Bernstein coefficients of c on [0, 1] have one strict sign: the
 * cubic has no root there. */
LRT_RIBBON_FN int lrt_rib_no_root(const float *c) {
  const float b0 = c[0], b1 = c[0] + c[1] / 3.0f,
              b2 = c[0] + 2.0f * c[1] / 3.0f + c[2] / 3.0f, b3 = c[0] + c[1] + c[2] + c[3];
  return (b0 > 0.0f && b1 > 0.0f && b2 > 0.0f && b3 > 0.0f) ||
         (b0 < 0.0f && b1 < 0.0f && b2 < 0.0f && b3 < 0.0f);
}

/* Outward tube normal at P with axis parameter u. With F2 = (P - C(w)).C'(w)
 * = 0 defining w(P), the gradient of |P - C|^2 - r^2 is
 * 2 (e - r r' C' / (C'.C' - e.C'')). u = 0 and u = 1 are the end spheres. */
LRT_RIBBON_FN void lrt_ribbon_tube_normal(const float *p0, const float *p1, const float *p2,
                                          float r0, float r1, const float *P, float u, float *n) {
  float e[3], t1[3], t2[3];
  for (int a = 0; a < 3; ++a) {
    const float c1 = 2.0f * (p1[a] - p0[a]), c2 = p0[a] - 2.0f * p1[a] + p2[a];
    e[a] = P[a] - (p0[a] + (c1 + c2 * u) * u);
    t1[a] = c1 + 2.0f * c2 * u;
    t2[a] = 2.0f * c2;
  }
  if (u > 0.0f && u < 1.0f) {
    const float den = lrt_rib_dot(t1, t1) - lrt_rib_dot(e, t2);
    if (den > 1e-3f * lrt_rib_dot(t1, t1)) {
      const float k = (r0 + u * (r1 - r0)) * (r1 - r0) / den;
      for (int a = 0; a < 3; ++a) e[a] -= k * t1[a];
    }
  }
  const float l = sqrtf(lrt_rib_dot(e, e));
  for (int a = 0; a < 3; ++a) n[a] = l > 0.0f ? e[a] / l : (a == 2 ? 1.0f : 0.0f);
}

/* First hit with tmin <= t < tmax; returns t and the axis parameter *u, or a
 * negative value. A ray starting inside a piece (leaving its surface) does not
 * hit it: the pieces of a chain overlap slightly at joints.
 *
 * Candidates: at every closest point of the ray and the axis, the local
 * cylinder around the tangent; then the end spheres. Each is refined by Newton
 * on the curved surface (up to 8 steps; glancing rays need more than 4); the result is accepted only if it satisfies
 * the surface equation, otherwise the local cylinder / sphere is used. */
LRT_RIBBON_FN float lrt_ribbon_tube_hit(const float *p0, const float *p1, const float *p2, float r0,
                                        float r1, const float *org, const float *dir, float tmin,
                                        float tmax, float *uhit) {
  const float dd = lrt_rib_dot(dir, dir);
  const float dlen = sqrtf(dd);
  if (!(dlen > 1e-20f)) return -1.0f;
  const float D[3] = {dir[0] / dlen, dir[1] / dlen, dir[2] / dlen};
  float c1[3], c2[3], pm[3], O[3], m0[3];
  for (int a = 0; a < 3; ++a) {
    c1[a] = 2.0f * (p1[a] - p0[a]);
    c2[a] = p0[a] - 2.0f * p1[a] + p2[a];
    pm[a] = 0.25f * p0[a] + 0.5f * p1[a] + 0.25f * p2[a] - org[a];
  }
  /* Work near the segment. */
  float tref = lrt_rib_dot(pm, dir) / dd;
  if (!(tref > 0.0f)) tref = 0.0f;
  for (int a = 0; a < 3; ++a) {
    O[a] = org[a] + tref * dir[a];
    m0[a] = p0[a] - O[a];
  }
  /* Components across the ray. */
  const float d0 = lrt_rib_dot(m0, D), d1 = lrt_rib_dot(c1, D), d2 = lrt_rib_dot(c2, D);
  float q0[3], q1[3], q2[3];
  for (int a = 0; a < 3; ++a) {
    q0[a] = m0[a] - d0 * D[a];
    q1[a] = c1[a] - d1 * D[a];
    q2[a] = c2[a] - d2 * D[a];
  }
  const float g[4] = {lrt_rib_dot(q0, q1), 2.0f * lrt_rib_dot(q0, q2) + lrt_rib_dot(q1, q1),
                      3.0f * lrt_rib_dot(q1, q2), 2.0f * lrt_rib_dot(q2, q2)};
  float roots[3];
  const int nr = lrt_rib_no_root(g) ? 0 : lrt_rib_roots3(g, roots);
  const float dr = r1 - r0;
  float bt = tmax;
  int hit = 0;
  for (int i = 0; i < nr + 2; ++i) {
    const int cap = i >= nr;
    const float u = cap ? (float)(i - nr) : roots[i];
    const float r = r0 + u * dr;
    if (!(r > 0.0f)) continue;
    float x[3], C[3], ctr[3];
    for (int a = 0; a < 3; ++a) {
      x[a] = q0[a] + (q1[a] + q2[a] * u) * u;
      C[a] = m0[a] + (c1[a] + c2[a] * u) * u; /* relative to O */
      ctr[a] = C[a];
    }
    const float x2 = lrt_rib_dot(x, x);
    if (!(x2 <= r * r)) continue;
    const float h = sqrtf(r * r - x2), sc = d0 + (d1 + d2 * u) * u;
    float s0 = sc - h, w0 = u;
    int fall = cap;
    if (!cap) {
      float T[3];
      for (int a = 0; a < 3; ++a) T[a] = c1[a] + 2.0f * c2[a] * u;
      const float cl = sqrtf(lrt_rib_dot(T, T));
      if (!(cl > 1e-20f)) continue;
      const float ct = lrt_rib_dot(T, D) / cl;
      const float st = sqrtf(1.0f - ct * ct > 0.0f ? 1.0f - ct * ct : 0.0f);
      if (st > 1e-3f) {
        s0 = sc - h / st;
        float ax = 0.0f;
        for (int a = 0; a < 3; ++a) ax += (D[a] * s0 - C[a]) * T[a];
        ax /= cl;
        w0 = u + ax / cl;
        for (int a = 0; a < 3; ++a) ctr[a] = C[a] + T[a] / cl * ax;
        fall = w0 >= 0.0f && w0 <= 1.0f;
      }
    }
    /* Newton: F1 = |P(s) - C(w)|^2 - r(w)^2, F2 = (P(s) - C(w)).C'(w). */
    float s = s0, w = w0 < 0.0f ? 0.0f : (w0 > 1.0f ? 1.0f : w0), e[3], t1[3];
    for (int it = 0; it < 8; ++it) {
      for (int a = 0; a < 3; ++a) {
        e[a] = D[a] * s - (m0[a] + (c1[a] + c2[a] * w) * w);
        t1[a] = c1[a] + 2.0f * c2[a] * w;
      }
      const float rw = r0 + w * dr, f2 = lrt_rib_dot(e, t1);
      const float f1 = lrt_rib_dot(e, e) - rw * rw;
      const float j11 = 2.0f * lrt_rib_dot(e, D), j12 = -2.0f * f2 - 2.0f * rw * dr;
      const float j21 = lrt_rib_dot(D, t1);
      const float j22 = 2.0f * lrt_rib_dot(e, c2) - lrt_rib_dot(t1, t1);
      const float det = j11 * j22 - j12 * j21;
      if (!(fabsf(det) > 1e-30f)) break;
      const float ds = (f1 * j22 - j12 * f2) / det;
      s -= ds;
      w -= (j11 * f2 - j21 * f1) / det;
      if (fabsf(ds) <= 1e-5f * r) break;
    }
    float sh = s0, uh = w0;
    int ok = 0;
    if (w >= 0.0f && w <= 1.0f) {
      for (int a = 0; a < 3; ++a) {
        e[a] = D[a] * s - (m0[a] + (c1[a] + c2[a] * w) * w);
        t1[a] = c1[a] + 2.0f * c2[a] * w;
      }
      const float rw = r0 + w * dr, el = sqrtf(lrt_rib_dot(e, e)), tl = sqrtf(lrt_rib_dot(t1, t1));
      /* On the surface, and on its front. */
      if (fabsf(el - rw) <= 1e-3f * rw && fabsf(lrt_rib_dot(e, t1)) <= 1e-2f * rw * tl) {
        float en[3];
        const float den = lrt_rib_dot(t1, t1) - 2.0f * lrt_rib_dot(e, c2);
        const float k = den > 1e-3f * tl * tl ? rw * dr / den : 0.0f;
        for (int a = 0; a < 3; ++a) en[a] = e[a] - k * t1[a];
        if (lrt_rib_dot(en, D) <= 0.0f) {
          ok = 1;
          sh = s;
          uh = w;
          for (int a = 0; a < 3; ++a) ctr[a] = D[a] * s - e[a];
        }
      }
    }
    if (!ok && !fall) continue;
    const float t = tref + sh / dlen;
    if (!(t >= tmin && t < bt)) continue;
    float q[3];
    for (int a = 0; a < 3; ++a) q[a] = org[a] - O[a] - ctr[a];
    if (lrt_rib_dot(q, q) <= 1.0004f * r * r) continue;
    bt = t;
    *uhit = uh;
    hit = 1;
  }
  return hit ? bt : -1.0f;
}

/* First hit of the strip with tmin <= t < tmax; returns t, *u and *v, or a
 * negative value. The ray meets the strip where C(u) - O is coplanar with dir
 * and w(u): det(C(u) - O, dir, w(u)) = 0, a cubic in u; n = dir x w recovers
 * t and v at each root. */
LRT_RIBBON_FN float lrt_ribbon_strip_hit(const float *p0, const float *p1, const float *p2,
                                         const float *w0, const float *w1, const float *org,
                                         const float *dir, float tmin, float tmax, float *uhit,
                                         float *vhit) {
  const float dd = lrt_rib_dot(dir, dir);
  if (!(dd > 1e-20f)) return -1.0f;
  float m0[3], c1[3], c2[3], dw[3], pm[3];
  for (int a = 0; a < 3; ++a) {
    c1[a] = 2.0f * (p1[a] - p0[a]);
    c2[a] = p0[a] - 2.0f * p1[a] + p2[a];
    dw[a] = w1[a] - w0[a];
    pm[a] = 0.25f * p0[a] + 0.5f * p1[a] + 0.25f * p2[a] - org[a];
  }
  float tref = lrt_rib_dot(pm, dir) / dd;
  if (!(tref > 0.0f)) tref = 0.0f;
  for (int a = 0; a < 3; ++a) m0[a] = p0[a] - (org[a] + tref * dir[a]);
  float q0[3], q1[3], q2[3];
  lrt_rib_cross(q0, m0, dir);
  lrt_rib_cross(q1, c1, dir);
  lrt_rib_cross(q2, c2, dir);
  const float k[4] = {lrt_rib_dot(q0, w0), lrt_rib_dot(q1, w0) + lrt_rib_dot(q0, dw),
                      lrt_rib_dot(q2, w0) + lrt_rib_dot(q1, dw), lrt_rib_dot(q2, dw)};
  if (lrt_rib_no_root(k)) return -1.0f;
  float roots[3];
  const int nr = lrt_rib_roots3(k, roots);
  float bt = tmax;
  int hit = 0;
  for (int i = 0; i < nr; ++i) {
    const float u = roots[i];
    float Co[3], w[3], n[3], x[3];
    for (int a = 0; a < 3; ++a) {
      Co[a] = m0[a] + (c1[a] + c2[a] * u) * u;
      w[a] = w0[a] + dw[a] * u;
    }
    lrt_rib_cross(n, dir, w);
    const float den = lrt_rib_dot(n, n);
    if (!(den > 1e-12f * dd * lrt_rib_dot(w, w))) continue; /* dir parallel to w */
    lrt_rib_cross(x, Co, w);
    const float t = tref + lrt_rib_dot(x, n) / den;
    lrt_rib_cross(x, Co, dir);
    const float v = lrt_rib_dot(x, n) / den;
    if (!(v >= -1.0f && v <= 1.0f)) continue;
    if (!(t >= tmin && t < bt)) continue;
    bt = t;
    *uhit = u;
    *vhit = v;
    hit = 1;
  }
  return hit ? bt : -1.0f;
}

/* Strip normal C'(u) x w(u) at u, facing against dir. The v C'(u) x w' term of
 * a twisting strip is left out: the authored curve normal is what is shaded. */
LRT_RIBBON_FN void lrt_ribbon_strip_normal(const float *p0, const float *p1, const float *p2,
                                           const float *w0, const float *w1, const float *dir,
                                           float u, float *n) {
  float t[3], w[3];
  for (int a = 0; a < 3; ++a) {
    t[a] = 2.0f * (p1[a] - p0[a]) + 2.0f * (p0[a] - 2.0f * p1[a] + p2[a]) * u;
    w[a] = w0[a] + (w1[a] - w0[a]) * u;
  }
  lrt_rib_cross(n, t, w);
  float l = sqrtf(lrt_rib_dot(n, n));
  if (!(l > 0.0f)) {
    for (int a = 0; a < 3; ++a) n[a] = -dir[a];
    l = sqrtf(lrt_rib_dot(n, n));
  }
  if (lrt_rib_dot(n, dir) > 0.0f) l = -l;
  for (int a = 0; a < 3; ++a) n[a] /= l;
}

/* Box of a segment whose surface stays within r of its axis; mag: the largest
 * |coordinate| of the scene, for rounding. The axis lies in the hull of its
 * control points; 1.002: the acceptance tolerance of the Newton result. */
LRT_RIBBON_FN void lrt_ribbon_bounds(const float *p0, const float *p1, const float *p2, float r,
                                     float mag, float *bmin, float *bmax) {
  const float pad = r * 1.002f + 4.0e-6f * mag;
  for (int a = 0; a < 3; ++a) {
    float lo = p0[a] < p1[a] ? p0[a] : p1[a], hi = p0[a] > p1[a] ? p0[a] : p1[a];
    lo = p2[a] < lo ? p2[a] : lo;
    hi = p2[a] > hi ? p2[a] : hi;
    bmin[a] = lo - pad;
    bmax[a] = hi + pad;
  }
}

#endif /* LIGHTRT_RIBBON_KERNEL_H_ */
