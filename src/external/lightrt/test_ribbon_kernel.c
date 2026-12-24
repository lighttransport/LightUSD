/* lightrt_ribbon_kernel.h against brute-force double-precision references:
 * hit/miss, t and normal, at several scene scales, plus boxes seen from far
 * away. Exit status 0 when every check passes. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lightrt_ribbon_kernel.h"

static uint32_t g_s = 2463534242u;
static double rnd(void) {
  g_s ^= g_s << 13; g_s ^= g_s >> 17; g_s ^= g_s << 5;
  return (g_s >> 8) / 16777216.0;
}
static double rr(double a, double b) { return a + (b - a) * rnd(); }
static double dot(const double *a, const double *b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }

typedef struct { double p[3][3], r0, r1, w0[3], w1[3]; } Seg;

static void axis(const Seg *g, double u, double *C, double *T) {
  for (int a = 0; a < 3; ++a) {
    double c1 = 2 * (g->p[1][a] - g->p[0][a]), c2 = g->p[0][a] - 2 * g->p[1][a] + g->p[2][a];
    C[a] = g->p[0][a] + (c1 + c2 * u) * u;
    if (T) T[a] = c1 + 2 * c2 * u;
  }
}
static double foot(const Seg *g, const double *P, double w) {
  double C[3], T[3];
  axis(g, w, C, T);
  return (P[0]-C[0])*T[0] + (P[1]-C[1])*T[1] + (P[2]-C[2])*T[2];
}
/* min over the feet of |P - C| - r, and the end spheres; *u the minimizer */
static double sdf(const Seg *g, const double *P, double *u) {
  double best = 1e30;
  for (int k = 0; k <= 16; ++k) {
    double w = k / 16.0, C[3];
    if (k < 16) {
      double lo = w, hi = w + 1 / 16.0, fl = foot(g, P, lo), fh = foot(g, P, hi);
      if (fl * fh < 0) {
        for (int i = 0; i < 45; ++i) {
          double m = .5 * (lo + hi);
          if (foot(g, P, m) * fl > 0) lo = m; else hi = m;
        }
        double m = .5 * (lo + hi), d[3];
        axis(g, m, C, 0);
        for (int a = 0; a < 3; ++a) d[a] = P[a] - C[a];
        double v = sqrt(dot(d, d)) - (g->r0 + m * (g->r1 - g->r0));
        if (v < best) { best = v; *u = m; }
      }
    }
    if (k == 0 || k == 16) {
      double d[3];
      axis(g, w, C, 0);
      for (int a = 0; a < 3; ++a) d[a] = P[a] - C[a];
      double v = sqrt(dot(d, d)) - (k ? g->r1 : g->r0);
      if (v < best) { best = v; *u = w; }
    }
  }
  return best;
}

static void rand_seg(Seg *g, double scale, double taper) {
  double h[3];
  for (int a = 0; a < 3; ++a) {
    g->p[0][a] = rr(-.2, .2) + (a == 0 ? -.5 : 0);
    g->p[2][a] = rr(-.2, .2) + (a == 0 ? .5 : 0);
    g->p[1][a] = .5 * (g->p[0][a] + g->p[2][a]) + rr(-.25, .25);
    h[a] = rr(-1, 1);
  }
  g->r0 = rr(.01, .1);
  g->r1 = g->r0 * rr(1 - taper, 1 + taper);
  double t[3] = {1, rr(-.3, .3), rr(-.3, .3)};
  double w[3] = {t[1]*h[2]-t[2]*h[1], t[2]*h[0]-t[0]*h[2], t[0]*h[1]-t[1]*h[0]}, l = sqrt(dot(w, w));
  for (int a = 0; a < 3; ++a) {
    g->w0[a] = w[a] / l * g->r0 * scale;
    g->w1[a] = (w[a] / l + rr(-.4, .4)) * g->r1 * scale;
    for (int k = 0; k < 3; ++k) g->p[k][a] *= scale;
  }
  g->r0 *= scale;
  g->r1 *= scale;
}

static int g_fail;
static void expect(int ok, const char *what) {
  if (!ok) { printf("FAIL: %s\n", what); g_fail++; }
}

static void ray_at(const Seg *g, double scale, double dist, double spread, float *o, float *d) {
  double C[3], v[3], l;
  axis(g, rr(-.02, 1.02), C, 0);
  do { for (int a = 0; a < 3; ++a) v[a] = rr(-1, 1); l = sqrt(dot(v, v)); } while (l > 1 || l < .1);
  double len = rr(.5, 2);
  for (int a = 0; a < 3; ++a) {
    d[a] = (float)(v[a] / l * len);
    o[a] = (float)(C[a] + rr(-1, 1) * spread * g->r0 - v[a] / l * dist * scale);
  }
}

typedef float (*tube_fn)(const float *, const float *, const float *, float, float, const float *,
                         const float *, float, float, float *);

/* exact: no hit may be lost or come from a farther part of the tube. */
static void test_tube(tube_fn fn, int exact, double scale, double taper, int n) {
  long hits = 0, mism = 0, bad_t = 0, bad_n = 0, sharp = 0;
  double worst_n = 0;
  for (int it = 0; it < n; ++it) {
    Seg g;
    rand_seg(&g, scale, taper);
    float o[3], d[3], p[3][3], u = 0;
    ray_at(&g, scale, 2, 1.5, o, d);
    for (int k = 0; k < 3; ++k) for (int a = 0; a < 3; ++a) p[k][a] = (float)g.p[k][a];
    float mag = 0;
    for (int a = 0; a < 3; ++a) mag = fabsf(o[a]) > mag ? fabsf(o[a]) : mag;
    float len = sqrtf(lrt_rib_dot(d, d));
    float t = fn(p[0], p[1], p[2], (float)g.r0, (float)g.r1, o, d, lrt_ribbon_tmin(mag, len), 1e30f, &u);
    /* reference: sphere-trace-like march to the first sign change */
    double s = 0, w = 0, P[3], D[3], O[3];
    for (int a = 0; a < 3; ++a) { D[a] = d[a] / (double)len; O[a] = o[a]; }
    double v = 1, vmin = 1e30, prev = 0;
    int hit = 0;
    while (s < 4 * scale) {
      for (int a = 0; a < 3; ++a) P[a] = O[a] + s * D[a];
      v = sdf(&g, P, &w);
      vmin = v < vmin ? v : vmin;
      if (v <= 0) { hit = 1; break; }
      prev = s;
      double step = v * .7;
      s += step > 1e-3 * g.r0 ? step : 1e-3 * g.r0;
    }
    if (hit) {
      double lo = prev, hi = s;
      for (int i = 0; i < 40; ++i) {
        double m = .5 * (lo + hi);
        for (int a = 0; a < 3; ++a) P[a] = O[a] + m * D[a];
        if (sdf(&g, P, &w) > 0) lo = m; else hi = m;
      }
      s = hi;
      hits++;
    }
    int kh = t > 0;
    if (kh != hit) {
      /* skip rays grazing the silhouette within 1% of the radius */
      if (!hit && vmin < 1e-2 * g.r0) continue;
      if (hit) {
        double deep = 0;
        for (int i = 1; i < 60; ++i) {
          double q[3], x;
          for (int a = 0; a < 3; ++a) q[a] = O[a] + (s + i * .05 * g.r0) * D[a];
          double z = sdf(&g, q, &x);
          deep = z < deep ? z : deep;
        }
        if (deep > -1e-2 * g.r0) continue;
      }
      mism++;
      continue;
    }
    if (!hit) continue;
    double N[3], h = 1e-5 * scale, x, nn;
    for (int a = 0; a < 3; ++a) P[a] = O[a] + s * D[a];
    for (int a = 0; a < 3; ++a) {
      double A[3] = {P[0], P[1], P[2]}, B[3] = {P[0], P[1], P[2]};
      A[a] += h; B[a] -= h;
      N[a] = sdf(&g, A, &x) - sdf(&g, B, &x);
    }
    nn = sqrt(dot(N, N));
    double cosi = fabs(dot(N, D)) / nn;
    if (cosi < .1) { sharp++; continue; } /* grazing: t is ill-conditioned */
    if (fabs(t * (double)len - s) > 2e-2 * g.r0) { bad_t++; continue; }
    float Pf[3], nf[3];
    for (int a = 0; a < 3; ++a) Pf[a] = o[a] + t * d[a];
    lrt_ribbon_tube_normal(p[0], p[1], p[2], (float)g.r0, (float)g.r1, Pf, u, nf);
    double c = (N[0]*nf[0] + N[1]*nf[1] + N[2]*nf[2]) / nn, err = c < 1 ? acos(c) : 0;
    /* the crease where the end sphere meets the tube has two normals */
    if (w < 1e-3 || w > 1 - 1e-3 || u < 1e-3f || u > 1 - 1e-3f) continue;
    worst_n = err > worst_n ? err : worst_n;
    if (err > 2e-2) bad_n++;
  }
  printf("%s scale %-7g taper %.1f: %d rays, %ld hits, hit/miss mismatch %ld, |dt| bad %ld, "
         "normal bad %ld (worst %.2e rad), grazing %ld\n",
         exact ? "first" : "tube ", scale, taper, n, hits, mism, bad_t, bad_n, worst_n, sharp);
  expect(hits > n / 4, "tube: too few hits to be meaningful");
  if (exact) expect(mism == 0 && bad_t == 0, "tube_first: wrong part of the tube");
  expect(mism <= n / 1000 && bad_t <= n / 500 && bad_n <= n / 500, "tube vs reference");
}

/* Strip: rays through a known point S(u, v); the kernel must find it or a
 * nearer point, and its answer must lie on the ray and the strip. */
static void test_strip(double scale, int n) {
  long lost = 0, off = 0;
  for (int it = 0; it < n; ++it) {
    Seg g;
    rand_seg(&g, scale, .5);
    double u = rr(.01, .99), v = rr(-.99, .99), C[3], T[3], q[3], l;
    axis(&g, u, C, T);
    float o[3], d[3], p[3][3], w0[3], w1[3], uh = 0, vh = 0;
    do { for (int a = 0; a < 3; ++a) q[a] = rr(-1, 1); l = sqrt(dot(q, q)); } while (l > 1 || l < .1);
    double W[3], nn[3];
    for (int a = 0; a < 3; ++a) W[a] = g.w0[a] + u * (g.w1[a] - g.w0[a]);
    nn[0] = T[1]*W[2]-T[2]*W[1]; nn[1] = T[2]*W[0]-T[0]*W[2]; nn[2] = T[0]*W[1]-T[1]*W[0];
    if (fabs(dot(nn, q)) < .1 * l * sqrt(dot(nn, nn))) continue; /* grazing */
    for (int a = 0; a < 3; ++a) {
      d[a] = (float)(q[a] / l);
      o[a] = (float)(C[a] + v * W[a] - 2 * scale * q[a] / l);
      w0[a] = (float)g.w0[a];
      w1[a] = (float)g.w1[a];
      for (int k = 0; k < 3; ++k) p[k][a] = (float)g.p[k][a];
    }
    float t = lrt_ribbon_strip_hit(p[0], p[1], p[2], w0, w1, o, d, 0.0f, 1e30f, &uh, &vh);
    if (!(t > 0) || t > 2 * scale * (1 + 1e-4)) { lost++; continue; }
    axis(&g, uh, C, 0);
    double e = 0;
    for (int a = 0; a < 3; ++a) {
      double s = C[a] + vh * (g.w0[a] + uh * (g.w1[a] - g.w0[a])) - (o[a] + (double)t * d[a]);
      e += s * s;
    }
    if (sqrt(e) > 1e-5 * scale) off++;
  }
  printf("strip scale %-7g: %d rays, known hits lost %ld, off the ray %ld\n", scale, n, lost, off);
  expect(lost == 0 && off == 0, "strip vs known points");
}

/* A hit found by the kernel must pass the usual slab test of its box, also
 * when the ray starts far away. */
static void test_box(double dist, int n) {
  long hits = 0, culled = 0;
  for (int it = 0; it < n; ++it) {
    Seg g;
    rand_seg(&g, 1, .5);
    float o[3], d[3], p[3][3], u, b0[3], b1[3];
    ray_at(&g, 1, dist, 1.05, o, d);
    for (int k = 0; k < 3; ++k) for (int a = 0; a < 3; ++a) p[k][a] = (float)g.p[k][a];
    if (!(lrt_ribbon_tube_hit(p[0], p[1], p[2], (float)g.r0, (float)g.r1, o, d, 0, 1e30f, &u) > 0))
      continue;
    hits++;
    lrt_ribbon_bounds(p[0], p[1], p[2], (float)(g.r0 > g.r1 ? g.r0 : g.r1), 1.0f, b0, b1);
    float lo = 0, hi = 1e30f;
    for (int a = 0; a < 3; ++a) {
      float inv = 1.0f / d[a], x = (b0[a] - o[a]) * inv, y = (b1[a] - o[a]) * inv;
      lo = fmaxf(lo, fminf(x, y));
      hi = fminf(hi, fmaxf(x, y));
    }
    if (!(hi >= lo)) culled++;
  }
  printf("box   distance %-7g: %ld hits, %ld culled by the box\n", dist, hits, culled);
  expect(culled == 0, "a hit's box is missed");
}

int main(void) {
  const double scales[4] = {1, 1e-4, 1e-2, 1e3};
  for (int i = 0; i < 4; ++i) {
    test_tube(lrt_ribbon_tube_hit, 0, scales[i], 0.0, 12000);
    test_tube(lrt_ribbon_tube_hit, 0, scales[i], 0.6, 12000);
    test_tube(lrt_ribbon_tube_first, 1, scales[i], 0.0, 12000);
    test_tube(lrt_ribbon_tube_first, 1, scales[i], 0.6, 12000);
    test_strip(scales[i], 40000);
  }
  test_box(2, 200000);
  test_box(1e3, 200000);
  test_box(1e4, 200000);
  printf(g_fail ? "lightrt_ribbon_kernel: FAILED\n" : "lightrt_ribbon_kernel: all tests passed\n");
  return g_fail != 0;
}
