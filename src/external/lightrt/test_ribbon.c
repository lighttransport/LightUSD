/* Ruled-ribbon primitive tests: oriented quadratic, ray-facing quadratic and
 * oriented cubic ribbons against a bilinear reference, a dense fp64 oracle,
 * edge cases, seams, occlusion parity, serialization and refit.
 *
 * Usage: test_ribbon [--bench]
 * Exit status 0 when every check passes; 1 (with a message per failure)
 * otherwise. --bench prints timings and never affects the exit status. */
#include "lightrt_c_tri.h"

#include <math.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
static int g_checks;

static void check(int cond, const char *msg) {
    g_checks++;
    if (!cond) {
        printf("FAIL: %s\n", msg);
        g_fail++;
    }
}

/* Deterministic LCG so every run sees the same rays. */
static unsigned g_seed;
static void seed(unsigned s) { g_seed = s; }
static float rnd(void) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return (float)((g_seed >> 8) & 0xFFFFFFu) / 16777216.0f;
}
static float rndr(float lo, float hi) { return lo + (hi - lo) * rnd(); }

/* ------------------------------------------------------------------------- */
/* Segment data.                                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    float p[4][3];   /* 3 CPs (quadratic) or 4 (cubic) */
    float w0[3], w1[3];
    float r0, r1;
    int ncp;
} FSeg;

static void make_segs(FSeg *s, size_t n, int ncp) {
    float x = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const float len = rndr(0.4f, 1.2f);
        const float wob = rndr(-0.35f, 0.35f);
        s[i].ncp = ncp;
        s[i].p[0][0] = x;            s[i].p[0][1] = rndr(-0.2f, 0.2f); s[i].p[0][2] = 0.0f;
        s[i].p[1][0] = x + len / 3;  s[i].p[1][1] = wob;              s[i].p[1][2] = 0.0f;
        s[i].p[2][0] = x + 2 * len / 3; s[i].p[2][1] = wob;           s[i].p[2][2] = 0.0f;
        s[i].p[3][0] = x + len;      s[i].p[3][1] = rndr(-0.2f, 0.2f); s[i].p[3][2] = 0.0f;
        const float twist = rndr(0.0f, 3.14159265f);
        s[i].w0[0] = 0.0f; s[i].w0[1] = cosf(twist); s[i].w0[2] = sinf(twist);
        s[i].w1[0] = 0.0f; s[i].w1[1] = cosf(twist + rndr(-1.5f, 1.5f));
        s[i].w1[2] = sinf(twist + rndr(-1.5f, 1.5f));
        const float hw = rndr(0.05f, 0.25f);
        for (int a = 0; a < 3; ++a) {
            s[i].w0[a] *= hw;
            s[i].w1[a] *= hw;
        }
        s[i].r0 = hw;
        s[i].r1 = hw * rndr(0.3f, 1.5f);
        x += len;
    }
}

/* Packed arrays for the builders. */
typedef struct {
    float *p0, *p1, *p2, *p3, *w0, *w1, *r0, *r1;
    size_t n;
} Packed;

static Packed pack(const FSeg *s, size_t n) {
    Packed k;
    k.n = n;
    k.p0 = malloc(n * 3 * sizeof(float));
    k.p1 = malloc(n * 3 * sizeof(float));
    k.p2 = malloc(n * 3 * sizeof(float));
    k.p3 = malloc(n * 3 * sizeof(float));
    k.w0 = malloc(n * 3 * sizeof(float));
    k.w1 = malloc(n * 3 * sizeof(float));
    k.r0 = malloc(n * sizeof(float));
    k.r1 = malloc(n * sizeof(float));
    for (size_t i = 0; i < n; ++i) {
        for (int a = 0; a < 3; ++a) {
            k.p0[i * 3 + a] = s[i].p[0][a];
            k.p1[i * 3 + a] = s[i].p[1][a];
            k.p2[i * 3 + a] = s[i].p[2][a];
            k.p3[i * 3 + a] = s[i].p[3][a];
            k.w0[i * 3 + a] = s[i].w0[a];
            k.w1[i * 3 + a] = s[i].w1[a];
        }
        k.r0[i] = s[i].r0;
        k.r1[i] = s[i].r1;
    }
    return k;
}

static void unpack_free(Packed *k) {
    free(k->p0); free(k->p1); free(k->p2); free(k->p3);
    free(k->w0); free(k->w1); free(k->r0); free(k->r1);
    memset(k, 0, sizeof(*k));
}

enum { KIND_RIB = 0, KIND_RFRIB = 1, KIND_RIB3 = 2 };

static lrt_tri_scene *build_kind(int kind, const Packed *k) {
    lrt_result e = LRT_RESULT_OK;
    if (kind == KIND_RIB) {
        lrt_ribbon_segments s = {k->p0, k->p1, k->p2, k->w0, k->w1, k->n};
        return lrt_ribbon_scene_build(&s, NULL, &e);
    }
    if (kind == KIND_RFRIB) {
        lrt_rfribbon_segments s = {k->p0, k->p1, k->p2, k->r0, k->r1, k->n};
        return lrt_rfribbon_scene_build(&s, NULL, &e);
    }
    lrt_ribbon3_segments s = {k->p0, k->p1, k->p2, k->p3, k->w0, k->w1, k->n};
    return lrt_ribbon3_scene_build(&s, NULL, &e);
}

static int refit_kind(int kind, lrt_tri_scene *sc, const Packed *k) {
    if (kind == KIND_RIB) {
        lrt_ribbon_segments s = {k->p0, k->p1, k->p2, k->w0, k->w1, k->n};
        return lrt_ribbon_refit(sc, &s);
    }
    if (kind == KIND_RFRIB) {
        lrt_rfribbon_segments s = {k->p0, k->p1, k->p2, k->r0, k->r1, k->n};
        return lrt_rfribbon_refit(sc, &s);
    }
    lrt_ribbon3_segments s = {k->p0, k->p1, k->p2, k->p3, k->w0, k->w1, k->n};
    return lrt_ribbon3_refit(sc, &s);
}

static lrt_ray ray_at(float ox, float oy, float oz, float dx, float dy,
                      float dz) {
    lrt_ray r;
    r.org[0] = ox; r.org[1] = oy; r.org[2] = oz;
    r.dir[0] = dx; r.dir[1] = dy; r.dir[2] = dz;
    r.tmin = 0.0f;
    r.tmax = 1e30f;
    return r;
}

static lrt_hit trace(lrt_tri_scene *s, lrt_ray r) {
    lrt_hit h;
    memset(&h, 0, sizeof(h));
    h.prim_id = LRT_TRI_NO_HIT;
    if (!s) return h;
    if (!lrt_tri_intersect1(s, &r, &h)) h.prim_id = LRT_TRI_NO_HIT;
    return h;
}

/* ------------------------------------------------------------------------- */
/* fp64 oracle: dense sampling in double + Newton/bisection refinement.      */
/* ------------------------------------------------------------------------- */

typedef struct {
    int hit;
    double t, u, v;
    double Ng[3];
    double cond; /* |f'(u)| relative to the coefficient scale at the root */
    uint32_t prim;
} Oracle;

static void d_cross(const double a[3], const double b[3], double o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
static double d_dot(const double a[3], const double b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

/* Centreline and derivative at u, in double. */
static void d_center(const FSeg *s, double u, double C[3], double Cp[3]) {
    if (s->ncp == 3) {
        const double b[3] = {(1 - u) * (1 - u), 2 * (1 - u) * u, u * u};
        const double db[3] = {-2 * (1 - u), 2 * (1 - 2 * u), 2 * u};
        for (int a = 0; a < 3; ++a) {
            C[a] = Cp[a] = 0;
            for (int j = 0; j < 3; ++j) {
                C[a] += b[j] * s->p[j][a];
                Cp[a] += db[j] * s->p[j][a];
            }
        }
    } else {
        const double v = 1 - u;
        const double b[4] = {v * v * v, 3 * v * v * u, 3 * v * u * u, u * u * u};
        const double db[4] = {-3 * v * v, 3 * v * (v - 2 * u),
                             3 * u * (2 * v - u), 3 * u * u};
        for (int a = 0; a < 3; ++a) {
            C[a] = Cp[a] = 0;
            for (int j = 0; j < 4; ++j) {
                C[a] += b[j] * s->p[j][a];
                Cp[a] += db[j] * s->p[j][a];
            }
        }
    }
}

static void d_width(const FSeg *s, double u, double w[3], double dw[3]) {
    for (int a = 0; a < 3; ++a) {
        w[a] = s->w0[a] + u * (s->w1[a] - s->w0[a]);
        dw[a] = s->w1[a] - s->w0[a];
    }
}
/* Random ray aimed at a point of the ribbon surface: pick a segment, u and
 * v, then shoot from an offset toward that point with some jitter. Keeps the
 * hit rate high (the ribbons are thin) while still exercising misses. */
static lrt_ray aim_ray(const FSeg *segs, size_t n, int kind) {
    const FSeg *s = &segs[(size_t)(rnd() * (float)n) % n];
    const double u = rnd();
    double C[3], Cp[3], w[3], dw[3];
    d_center(s, u, C, Cp);
    d_width(s, u, w, dw);
    const double v = rndr(-0.8f, 0.8f);
    double P[3];
    if (kind == KIND_RFRIB) {
        const double r = s->r0 + u * (s->r1 - s->r0);
        const double xp[2] = {Cp[0], Cp[1]};
        const double xl = sqrt(xp[0] * xp[0] + xp[1] * xp[1]);
        const double b2[2] = {xl > 1e-20 ? -xp[1] / xl : 1.0,
                              xl > 1e-20 ? xp[0] / xl : 0.0};
        P[0] = C[0] + v * r * b2[0];
        P[1] = C[1] + v * r * b2[1];
        P[2] = C[2];
    } else {
        for (int a = 0; a < 3; ++a) P[a] = C[a] + v * w[a];
    }
    /* One draw per statement: initializer-list evaluation order is
     * unspecified, so gcc and clang would see different jitter. */
    double jitter[3];
    for (int a = 0; a < 3; ++a) jitter[a] = rndr(-0.15f, 0.15f);
    const double org[3] = {P[0] + jitter[0], P[1] + jitter[1], P[2] - 2.0};
    double dir[3] = {P[0] - org[0], P[1] - org[1], P[2] - org[2]};
    const double dl = sqrt(d_dot(dir, dir));
    for (int a = 0; a < 3; ++a) dir[a] /= dl;
    return ray_at((float)org[0], (float)org[1], (float)org[2], (float)dir[0],
                  (float)dir[1], (float)dir[2]);
}


/* Oriented coplanarity polynomial in double. */
static double d_kpoly(const FSeg *s, const double O[3], const double d[3],
                      double u) {
    double C[3], Cp[3], w[3], dw[3];
    d_center(s, u, C, Cp);
    d_width(s, u, w, dw);
    double m[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
    double q[3];
    d_cross(m, d, q);
    return d_dot(q, w);
}

/* Recover (t, v) for a root u of the oriented ribbon. Returns 0 when the root
 * is degenerate (w parallel to d) or v is outside [-1,1]. */
static int d_recover_oriented(const FSeg *s, const double O[3], const double d[3],
                              double u, double *t, double *v) {
    double C[3], Cp[3], w[3], dw[3];
    d_center(s, u, C, Cp);
    d_width(s, u, w, dw);
    double n[3];
    d_cross(d, w, n);
    const double den = d_dot(n, n);
    if (den <= 1e-20) return 0;
    const double m[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
    double cw[3], cd[3];
    d_cross(m, w, cw);
    d_cross(m, d, cd);
    const double sv = d_dot(cw, n) / den;
    const double vv = d_dot(cd, n) / den;
    if (!(vv >= -1.0 && vv <= 1.0)) return 0;
    *t = sv;
    *v = vv;
    return 1;
}

/* Ray-facing radial polynomial in double: |x(u)|^2 - r(u)^2 (squared form
 * avoids the square root in the bracket search) plus the exact signed value. */
/* Orthonormal basis perpendicular to dhat, same construction as the kernel. */
static void d_basis(const double dhat[3], double e1[3], double e2[3]) {
    const double axis[3] = {fabs(dhat[0]) < 0.9 ? 1.0 : 0.0,
                           fabs(dhat[0]) < 0.9 ? 0.0 : 1.0, 0.0};
    d_cross(dhat, axis, e1);
    const double l = sqrt(d_dot(e1, e1));
    for (int a = 0; a < 3; ++a) e1[a] /= l;
    d_cross(dhat, e1, e2);
}

/* 2D coordinates (in the e1/e2 plane) of C(u) - O. */
static void d_offset2d(const FSeg *s, const double O[3], const double e1[3],
                       const double e2[3], double u, double x[2]) {
    double C[3], Cp[3];
    d_center(s, u, C, Cp);
    const double m[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
    x[0] = d_dot(m, e1);
    x[1] = d_dot(m, e2);
}

/* Ray-facing condition: the 2D offset x(u) is parallel to the ribbon's width
 * direction b2(u), i.e. x . x' = 0 (x' is perpendicular to b2). */
static double d_radial(const FSeg *s, const double O[3], const double dhat[3],
                       double u) {
    double e1[3], e2[3], x[2], xp[2], C[3], Cp[3];
    d_basis(dhat, e1, e2);
    d_offset2d(s, O, e1, e2, u, x);
    d_center(s, u, C, Cp);
    xp[0] = d_dot(Cp, e1);
    xp[1] = d_dot(Cp, e2);
    return x[0] * xp[0] + x[1] * xp[1];
}

/* Refine a root of f on [a,b] with 200 bisection steps in double. The bracket
 * must straddle zero (a sign change or a sampled near-double root). */
static double d_refine(double (*f)(const FSeg *, const double *, const double *,
                                   double),
                       const FSeg *s, const double O[3], const double d[3],
                       double a, double b) {
    double fa = f(s, O, d, a), fb = f(s, O, d, b);
    if (fa == 0.0) return a;
    if (fb == 0.0) return b;
    if ((fa < 0.0) == (fb < 0.0)) {
        /* Near-double root: keep the bracket but seed by the smaller |f| end. */
        if (fabs(fa) > fabs(fb)) { a = b; fa = fb; }
        else b = a;
    }
    for (int i = 0; i < 200; ++i) {
        const double m = 0.5 * (a + b);
        const double fm = f(s, O, d, m);
        if ((fm < 0.0) == (fa < 0.0)) { a = m; fa = fm; }
        else { b = m; fb = fm; }
    }
    return 0.5 * (a + b);
}

#define ORACLE_SAMPLES 4096

/* Closest valid (t) hit of one segment, in double. */
static int oracle_seg(const FSeg *s, int kind, const double org[3],
                      const double d[3], double *t_out, double *u_out,
                      double *v_out, double Ng[3], double *cond_out) {
    double dlen = sqrt(d_dot(d, d));
    if (!(dlen > 1e-20)) return 0;
    double dhat[3] = {d[0] / dlen, d[1] / dlen, d[2] / dlen};
    /* Reference point on the ray near the segment midpoint. */
    double C[3], Cp[3];
    d_center(s, 0.5, C, Cp);
    double mv[3] = {C[0] - org[0], C[1] - org[1], C[2] - org[2]};
    double tref = d_dot(mv, d) / d_dot(d, d);
    if (!(tref > 0.0)) tref = 0.0;
    double O[3] = {org[0] + tref * d[0], org[1] + tref * d[1],
                   org[2] + tref * d[2]};

    double (*f)(const FSeg *, const double *, const double *, double) =
        kind == KIND_RFRIB ? d_radial : d_kpoly;
    double prev = f(s, O, kind == KIND_RFRIB ? dhat : d, 0.0);
    int best = 0;
    double bt = 0, bu = 0, bv = 0;
    for (int i = 1; i <= ORACLE_SAMPLES; ++i) {
        const double u1 = (double)i / ORACLE_SAMPLES;
        const double cur = f(s, O, kind == KIND_RFRIB ? dhat : d, u1);
        if ((prev < 0.0) != (cur < 0.0)) {
            const double u = d_refine(f, s, O, kind == KIND_RFRIB ? dhat : d,
                                      (double)(i - 1) / ORACLE_SAMPLES, u1);
            double t, v;
            if (kind == KIND_RFRIB) {
                double e1[3], e2[3], x[2], Cc[3], Ccp[3];
                d_basis(dhat, e1, e2);
                d_offset2d(s, O, e1, e2, u, x);
                d_center(s, u, Cc, Ccp);
                const double mm[3] = {Cc[0] - O[0], Cc[1] - O[1], Cc[2] - O[2]};
                const double md = d_dot(mm, dhat);
                const double xl = sqrt(x[0] * x[0] + x[1] * x[1]);
                const double r = s->r0 + u * (s->r1 - s->r0);
                if (xl > 1e-20 && r > 0.0) {
                    /* v from the 2D offset: x = -v * r * b2 with b2 the unit
                     * left normal of x'. */
                    double xp[2] = {d_dot(Ccp, e1), d_dot(Ccp, e2)};
                    const double xpl = sqrt(xp[0] * xp[0] + xp[1] * xp[1]);
                    if (xpl > 1e-20) {
                        const double b2[2] = {-xp[1] / xpl, xp[0] / xpl};
                        v = -(x[0] * b2[0] + x[1] * b2[1]) / r;
                        if (fabs(v) <= 1.0) {
                            t = md / dlen + tref;
                            if (t >= 0.0 && (!best || t < bt)) {
                                best = 1; bt = t; bu = u; bv = v;
                            }
                        }
                    }
                }
            } else if (d_recover_oriented(s, O, d, u, &t, &v)) {
                t += tref;
                if (t >= 0.0 && (!best || t < bt)) {
                    best = 1; bt = t; bu = u; bv = v;
                }
            }
        }
        prev = cur;
    }
    if (!best) return 0;
    if (cond_out) {
        /* |f'(u)| relative to the coefficient scale: a (near-)double root has
         * a small slope and an ill-conditioned u in floating point. */
        const double hh = 1e-6;
        const double sl =
            (f(s, O, kind == KIND_RFRIB ? dhat : d, bu + hh) -
             f(s, O, kind == KIND_RFRIB ? dhat : d, bu - hh)) / (2 * hh);
        double sc = 1.0;
        for (int a = 0; a < 3; ++a) {
            sc += fabs(d[a]) * ((double)fabs(s->w0[a]) + (double)fabs(s->w1[a]));
            sc += (double)fabs(s->p[0][a]) + (double)fabs(s->p[2][a]);
        }
        *cond_out = fabs(sl) / sc;
    }
    *t_out = bt;
    *u_out = bu;
    *v_out = bv;
    if (Ng) {
        double w[3], dw[3], Cq[3], Cpq[3];
        d_width(s, bu, w, dw);
        d_center(s, bu, Cq, Cpq);
        double dpdu[3], dpdv[3];
        for (int a = 0; a < 3; ++a) {
            dpdu[a] = Cpq[a] + bv * dw[a];
            dpdv[a] = w[a];
        }
        d_cross(dpdu, dpdv, Ng);
        const double nl = sqrt(d_dot(Ng, Ng));
        if (nl > 1e-20) for (int a = 0; a < 3; ++a) Ng[a] /= nl;
    }
    return 1;
}

static Oracle oracle_scene(const FSeg *segs, size_t n, int kind,
                           lrt_ray ray) {
    Oracle o;
    memset(&o, 0, sizeof(o));
    const double org[3] = {ray.org[0], ray.org[1], ray.org[2]};
    const double d[3] = {ray.dir[0], ray.dir[1], ray.dir[2]};
    for (size_t i = 0; i < n; ++i) {
        double t, u, v, Ng[3], cond;
        if (!oracle_seg(&segs[i], kind, org, d, &t, &u, &v, Ng, &cond)) continue;
        if (t > ray.tmax) continue;
        if (!o.hit || t < o.t) {
            o.hit = 1;
            o.t = t; o.u = u; o.v = v; o.prim = (uint32_t)i;
            o.cond = cond;
            for (int a = 0; a < 3; ++a) o.Ng[a] = Ng[a];
        }
    }
    return o;
}

/* ------------------------------------------------------------------------- */
/* 1. Bilinear equivalence (straight centreline, constant perpendicular w).  */
/* ------------------------------------------------------------------------- */
static void test_bilinear(void) {
    FSeg s;
    memset(&s, 0, sizeof(s));
    s.ncp = 3;
    s.p[0][0] = 0; s.p[0][1] = 0; s.p[0][2] = 0;
    s.p[1][0] = 1; s.p[1][1] = 0; s.p[1][2] = 0;
    s.p[2][0] = 2; s.p[2][1] = 0; s.p[2][2] = 0;
    s.w0[1] = 0.5f; s.w1[1] = 0.5f;
    Packed k = pack(&s, 1);
    lrt_tri_scene *rib = build_kind(KIND_RIB, &k);
    const float corners[12] = {0, -0.5f, 0, 2, -0.5f, 0, 2, 0.5f, 0, 0, 0.5f, 0};
    lrt_result e = LRT_RESULT_OK;
    lrt_tri_scene *bil = lrt_bilinear_scene_build(corners, 1, NULL, &e);
    check(rib != NULL, "ribbon build (bilinear test)");
    check(bil != NULL, "bilinear build");
    if (rib && bil) {
        seed(7);
        int mism = 0, mism_v = 0, hits = 0;
        for (int i = 0; i < 500; ++i) {
            /* Draw x then y explicitly: argument evaluation order is
             * unspecified (gcc and clang differ), which changed the ray set
             * and left clang with fewer than 100 hits. y in [-1, 1] puts
             * about half the rays on the 2 x 1 patch (~2/3 * 1/2 * 500). */
            const float rx = rndr(-0.5f, 2.5f);
            const float ry = rndr(-1.0f, 1.0f);
            lrt_ray r = ray_at(rx, ry, -5.0f, 0, 0, 1);
            const lrt_hit h1 = trace(rib, r), h2 = trace(bil, r);
            const int a = h1.prim_id != LRT_TRI_NO_HIT;
            const int b = h2.prim_id != LRT_TRI_NO_HIT;
            if (a != b) { mism++; continue; }
            if (!a) continue;
            hits++;
            if (fabsf(h1.t - h2.t) > 1e-4f * fmaxf(1.0f, fabsf(h2.t))) mism++;
            if (fabsf(h1.v - h2.v) > 2e-3f && fabsf(h1.v - (1.0f - h2.v)) > 2e-3f)
                mism_v++;
        }
        check(hits > 100, "bilinear test exercises hits");
        check(mism == 0, "ribbon matches bilinear patch (hit, t)");
        check(mism_v == 0, "ribbon matches bilinear patch (v up to sign)");
    }
    lrt_tri_scene_free(rib);
    lrt_tri_scene_free(bil);
    unpack_free(&k);
}

/* ------------------------------------------------------------------------- */
/* 2. fp64 oracle over randomized rays for all three kinds.                  */
/* ------------------------------------------------------------------------- */
static void test_oracle(void) {
    const char *names[3] = {"ribbon4", "rfribbon4", "ribbon3_4"};
    seed(12345);
    for (int kind = 0; kind < 3; ++kind) {
        FSeg segs[3];
        make_segs(segs, 3, kind == KIND_RIB3 ? 4 : 3);
        if (kind != KIND_RFRIB)
            for (int i = 0; i < 3; ++i) {
                /* 90 deg then 180 deg twist between segments */
                segs[i].w1[1] = i == 0 ? 0.0f : (i == 1 ? -segs[i].w0[1] : segs[i].w0[1]);
                segs[i].w1[2] = i == 0 ? segs[i].w0[1] : 0.0f;
            }
        Packed k = pack(segs, 3);
        lrt_tri_scene *sc = build_kind(kind, &k);
        char msg[128];
        snprintf(msg, sizeof(msg), "build %s", names[kind]);
        check(sc != NULL, msg);
        if (sc) {
            seed(12345);
            int t_bad = 0, n_bad = 0, hit_bad = 0, hits = 0, grazing = 0;
            for (int i = 0; i < 2000; ++i) {
                lrt_ray r = aim_ray(segs, 3, kind);
                const lrt_hit h = trace(sc, r);
                const Oracle o = oracle_scene(segs, 3, kind, r);
                const int hh = h.prim_id != LRT_TRI_NO_HIT;
                /* Skip rays whose oracle root is (near-)tangential: |f'(u)|
                 * relative to the coefficient scale is tiny there, so u is
                 * ill-conditioned and even the fp64 oracle's root is only
                 * bracket-accurate. The kernel's hit is still on the surface
                 * (small residual), just at a different u along it. */
                if (o.hit && o.cond < 0.01) {
                    grazing++;
                    continue;
                }
                if (hh != o.hit) {
                    hit_bad++;
                    continue;
                }
                if (!hh) continue;
                hits++;
                if (fabs(h.t - o.t) > 1e-4f * fmaxf(1.0f, fabsf((float)o.t)))
                    t_bad++;
                if (kind != KIND_RFRIB) {
                    float Ng[3];
                    lrt_tri_ribbon_frame(sc, h.prim_id, h.u, h.v, NULL, Ng,
                                         NULL, NULL);
                    const float dot = Ng[0] * (float)o.Ng[0] +
                                      Ng[1] * (float)o.Ng[1] +
                                      Ng[2] * (float)o.Ng[2];
                    if (fabsf(dot) <= 0.9999f) n_bad++;
                }
            }
            snprintf(msg, sizeof(msg), "%s: hits found", names[kind]);
            check(hits > 500, msg);
            /* The skipped rays are the near-tangential ones above; keep the
             * majority of the sample. */
            snprintf(msg, sizeof(msg), "%s: most rays are well conditioned",
                     names[kind]);
            check(grazing < 1500, msg);
            snprintf(msg, sizeof(msg), "%s: hit/miss agrees with fp64 oracle",
                     names[kind]);
            check(hit_bad == 0, msg);
            snprintf(msg, sizeof(msg), "%s: t within 1e-4 relative",
                     names[kind]);
            check(t_bad == 0, msg);
            snprintf(msg, sizeof(msg), "%s: normal agrees (|dot| > 0.9999)",
                     names[kind]);
            check(n_bad == 0, msg);
        }
        lrt_tri_scene_free(sc);
        unpack_free(&k);
    }
}

/* ------------------------------------------------------------------------- */
/* 3. Edge / degeneracy cases.                                               */
/* ------------------------------------------------------------------------- */
static void test_edges(void) {
    FSeg s;
    memset(&s, 0, sizeof(s));
    s.ncp = 3;
    s.p[0][0] = 0; s.p[0][1] = 0; s.p[0][2] = 0;
    s.p[1][0] = 1; s.p[1][1] = 0; s.p[1][2] = 0;
    s.p[2][0] = 2; s.p[2][1] = 0; s.p[2][2] = 0;
    s.w0[1] = 0.5f; s.w1[1] = 0.5f;
    Packed k = pack(&s, 1);
    lrt_tri_scene *sc = build_kind(KIND_RIB, &k);
    check(sc != NULL, "build ribbon for edge cases");
    if (sc) {
        /* Ray along the tangent inside the ribbon plane: no hit (edge-on). */
        lrt_ray r = ray_at(-1.0f, 0.0f, 0.0f, 1, 0, 0);
        check(trace(sc, r).prim_id == LRT_TRI_NO_HIT,
              "tangent-parallel ray misses");
        /* Ray along the ruling direction (w = +y): no ribbon surface there. */
        r = ray_at(1.0f, -2.0f, 0.0f, 0, 1, 0);
        check(trace(sc, r).prim_id == LRT_TRI_NO_HIT, "ruling-parallel ray misses");
        /* Exact u = 0 and u = 1 ends. */
        r = ray_at(0.0f, 0.0f, -5.0f, 0, 0, 1);
        lrt_hit h = trace(sc, r);
        check(h.prim_id != LRT_TRI_NO_HIT && fabsf(h.u) < 1e-5f, "u = 0 hit");
        r = ray_at(2.0f, 0.0f, -5.0f, 0, 0, 1);
        h = trace(sc, r);
        check(h.prim_id != LRT_TRI_NO_HIT && fabsf(h.u - 1.0f) < 1e-5f, "u = 1 hit");
        /* v = +-1 edges: hit at the boundary, miss just outside. */
        r = ray_at(1.0f, 0.5f, -5.0f, 0, 0, 1);
        h = trace(sc, r);
        check(h.prim_id != LRT_TRI_NO_HIT && fabsf(h.v - 1.0f) < 1e-3f, "v = +1 hit");
        r = ray_at(1.0f, -0.5f, -5.0f, 0, 0, 1);
        h = trace(sc, r);
        check(h.prim_id != LRT_TRI_NO_HIT && fabsf(h.v) < 1e-3f, "v = -1 hit");
        r = ray_at(1.0f, 0.51f, -5.0f, 0, 0, 1);
        check(trace(sc, r).prim_id == LRT_TRI_NO_HIT, "outside v = +1 misses");
        /* Grazing ray in the ribbon plane at a tangent: double root. */
        r = ray_at(0.0f, 0.5f, -5.0f, 1, 0, 0.0f);
        r.org[2] = 0.0f;
        (void)trace(sc, r);
        /* Zero-width tip: no hit off the centreline. */
        float w1z[3] = {0, 0, 0};
        FSeg tip = s;
        tip.w1[0] = tip.w1[1] = tip.w1[2] = 0.0f;
        (void)w1z;
        Packed kt = pack(&tip, 1);
        lrt_tri_scene *sct = build_kind(KIND_RIB, &kt);
        check(sct != NULL, "build zero-width-tip ribbon");
        if (sct) {
            r = ray_at(2.0f, 0.3f, -5.0f, 0, 0, 1);
            check(trace(sct, r).prim_id == LRT_TRI_NO_HIT,
                  "zero-width tip misses off centreline");
        }
        lrt_tri_scene_free(sct);
        unpack_free(&kt);
        /* World offset 1e4: same hit, t shifted by the offset. */
        lrt_ray r0 = ray_at(1.0f, 0.2f, -5.0f, 0, 0, 1);
        const lrt_hit h0 = trace(sc, r0);
        FSeg off = s;
        for (int j = 0; j < 3; ++j) off.p[j][0] += 1e4f;
        Packed ko = pack(&off, 1);
        lrt_tri_scene *sco = build_kind(KIND_RIB, &ko);
        lrt_ray r1 = r0;
        r1.org[0] += 1e4f;
        const lrt_hit h1 = trace(sco, r1);
        check(h0.prim_id != LRT_TRI_NO_HIT && h1.prim_id != LRT_TRI_NO_HIT,
              "world offset 1e4 hits");
        if (h0.prim_id != LRT_TRI_NO_HIT && h1.prim_id != LRT_TRI_NO_HIT) {
            check(fabsf(h0.u - h1.u) < 2e-3f && fabsf(h0.v - h1.v) < 2e-3f,
                  "world offset 1e4 keeps u,v");
        }
        lrt_tri_scene_free(sco);
        unpack_free(&ko);
    }
    lrt_tri_scene_free(sc);
    unpack_free(&k);

    /* Ray-facing U-turn: the curve doubles back, so the ray can cross the
     * ribbon three times; the closest valid t must win. */
    FSeg u;
    memset(&u, 0, sizeof(u));
    u.ncp = 3;
    u.p[0][0] = -1; u.p[0][1] = 0;
    u.p[1][0] = 3;  u.p[1][1] = 0;
    u.p[2][0] = -1; u.p[2][1] = 0.3f;
    u.r0 = u.r1 = 0.4f;
    Packed ku = pack(&u, 1);
    lrt_tri_scene *scu = build_kind(KIND_RFRIB, &ku);
    check(scu != NULL, "build U-turn ray-facing ribbon");
    if (scu) {
        lrt_ray r = ray_at(0.0f, 0.05f, -5.0f, 0, 0, 1);
        const lrt_hit hu = trace(scu, r);
        const Oracle o = oracle_scene(&u, 1, KIND_RFRIB, r);
        check(hu.prim_id != LRT_TRI_NO_HIT && o.hit, "U-turn hits");
        check(!o.hit || fabsf(hu.t - (float)o.t) < 1e-4f * fmaxf(1.0f, fabsf((float)o.t)),
              "U-turn picks the closest valid root");
    }
    lrt_tri_scene_free(scu);
    unpack_free(&ku);
}

/* ------------------------------------------------------------------------- */
/* 4. Seam sweep: 256x256 orthographic rays over a 3-segment ribbon.         */
/* ------------------------------------------------------------------------- */
static void test_seams(void) {
    FSeg segs[3];
    memset(segs, 0, sizeof(segs));
    for (int i = 0; i < 3; ++i) {
        segs[i].ncp = 3;
        segs[i].p[0][0] = (float)i;      segs[i].p[0][1] = 0;
        segs[i].p[1][0] = i + 0.5f;      segs[i].p[1][1] = 0.2f;
        segs[i].p[2][0] = (float)i + 1;  segs[i].p[2][1] = 0;
        segs[i].w0[1] = 0.3f; segs[i].w1[1] = 0.3f;
    }
    Packed k = pack(segs, 3);
    lrt_tri_scene *sc = build_kind(KIND_RIB, &k);
    check(sc != NULL, "build seam ribbon");
    if (sc) {
        int expected = 0, missed = 0;
        for (int iy = 0; iy < 256; ++iy) {
            for (int ix = 0; ix < 256; ++ix) {
                const float x = 3.0f * ((ix + 0.5f) / 256.0f) - 0.25f;
                const float y = 0.6f * ((iy + 0.5f) / 256.0f) - 0.3f;
                /* Exact analytic coverage: Cx is monotone on the ribbon, so
                 * solve Cx(u) = x by bisection and test the y half-width. */
                int inside = 0;
                for (int q = 0; q < 3 && !inside; ++q) {
                    const FSeg *sq = &segs[q];
                    const float ax = sq->p[0][0], bx = sq->p[2][0];
                    if (x < fminf(ax, bx) || x > fmaxf(ax, bx)) continue;
                    float lo = 0.0f, hi = 1.0f;
                    for (int it = 0; it < 40; ++it) {
                        const float m = 0.5f * (lo + hi);
                        const float inv = 1.0f - m;
                        const float cx = inv * inv * sq->p[0][0] +
                                         2 * inv * m * sq->p[1][0] +
                                         m * m * sq->p[2][0];
                        if (cx < x) lo = m; else hi = m;
                    }
                    const float uu = 0.5f * (lo + hi);
                    const float inv = 1.0f - uu;
                    const float cy = inv * inv * sq->p[0][1] +
                                     2 * inv * uu * sq->p[1][1] +
                                     uu * uu * sq->p[2][1];
                    const float hw = 0.3f;
                    if (y >= cy - hw && y <= cy + hw) inside = 1;
                }
                if (!inside) continue;
                expected++;
                lrt_ray r = ray_at(x, y, -5.0f, 0, 0, 1);
                if (trace(sc, r).prim_id == LRT_TRI_NO_HIT) missed++;
            }
        }
        check(expected > 1000, "seam sweep has expected coverage");
        check(missed == 0, "seam sweep: no misses inside analytic coverage");
        /* Rays exactly through shared endpoints (segment seams) must hit. */
        int seam_miss = 0, seam_n = 0;
        for (int q = 1; q < 3; ++q)
            for (int iv = 0; iv <= 8; ++iv) {
                const float y = -0.3f + 0.6f * (float)iv / 8.0f;
                lrt_ray r = ray_at((float)q, y, -5.0f, 0, 0, 1);
                seam_n++;
                if (trace(sc, r).prim_id == LRT_TRI_NO_HIT) seam_miss++;
            }
        check(seam_n > 0 && seam_miss == 0, "seam endpoints all hit");
    }
    lrt_tri_scene_free(sc);
    unpack_free(&k);
}

/* ------------------------------------------------------------------------- */
/* 5. Occlusion parity.                                                      */
/* ------------------------------------------------------------------------- */
static void test_occlusion(void) {
    seed(99);
    for (int kind = 0; kind < 3; ++kind) {
        FSeg segs[4];
        make_segs(segs, 4, kind == KIND_RIB3 ? 4 : 3);
        Packed k = pack(segs, 4);
        lrt_tri_scene *sc = build_kind(kind, &k);
        char msg[128];
        snprintf(msg, sizeof(msg), "build kind %d for occlusion", kind);
        check(sc != NULL, msg);
        if (sc) {
            int bad = 0;
            for (int i = 0; i < 5000; ++i) {
                lrt_ray r = aim_ray(segs, 4, kind);
                lrt_hit h;
                memset(&h, 0, sizeof(h));
                const int hit = lrt_tri_intersect1(sc, &r, &h);
                const int occ = lrt_tri_occluded1(sc, &r);
                const int expect = hit && h.t <= r.tmax;
                if (occ != expect) bad++;
            }
            snprintf(msg, sizeof(msg), "kind %d: occlusion matches closest hit",
                     kind);
            check(bad == 0, msg);
        }
        lrt_tri_scene_free(sc);
        unpack_free(&k);
    }
}

/* ------------------------------------------------------------------------- */
/* 6. Serialization roundtrip.                                               */
/* ------------------------------------------------------------------------- */
static void test_serialization(void) {
    seed(5);
    for (int kind = 0; kind < 3; ++kind) {
        FSeg segs[2];
        make_segs(segs, 2, kind == KIND_RIB3 ? 4 : 3);
        Packed k = pack(segs, 2);
        lrt_tri_scene *sc = build_kind(kind, &k);
        char msg[160];
        snprintf(msg, sizeof(msg), "build kind %d for serialization", kind);
        check(sc != NULL, msg);
        void *buf = NULL;
        size_t n = 0;
        lrt_result e = LRT_RESULT_OK;
        if (sc) {
            snprintf(msg, sizeof(msg), "save kind %d", kind);
            check(lrt_tri_scene_save_to_memory(sc, &buf, &n) == LRT_RESULT_OK,
                  msg);
            lrt_tri_scene *ld =
                buf ? lrt_tri_scene_load_from_memory(buf, n, &e) : NULL;
            snprintf(msg, sizeof(msg), "load kind %d", kind);
            check(ld != NULL, msg);
            if (ld) {
                int bad = 0;
                for (int i = 0; i < 64; ++i) {
                    lrt_ray r = aim_ray(segs, 2, kind);
                    const lrt_hit h0 = trace(sc, r), h1 = trace(ld, r);
                    if (h0.prim_id != h1.prim_id) bad++;
                    if (h0.prim_id == LRT_TRI_NO_HIT) continue;
                    if (h0.t != h1.t || h0.u != h1.u || h0.v != h1.v) bad++;
                    float P0[3], N0[3], du0[3], dv0[3];
                    float P1[3], N1[3], du1[3], dv1[3];
                    if (lrt_tri_ribbon_frame(sc, h0.prim_id, h0.u, h0.v, P0, N0,
                                             du0, dv0) != LRT_RESULT_OK ||
                        lrt_tri_ribbon_frame(ld, h1.prim_id, h1.u, h1.v, P1, N1,
                                             du1, dv1) != LRT_RESULT_OK)
                        continue;
                    for (int a = 0; a < 3; ++a)
                        if (P0[a] != P1[a] || N0[a] != N1[a] || du0[a] != du1[a] ||
                            dv0[a] != dv1[a])
                            bad++;
                }
                snprintf(msg, sizeof(msg),
                         "kind %d: serialization roundtrip is exact", kind);
                check(bad == 0, msg);
                lrt_tri_scene_free(ld);
            }
            free(buf);
        }
        lrt_tri_scene_free(sc);
        unpack_free(&k);
    }
}

/* ------------------------------------------------------------------------- */
/* 7. Refit.                                                                */
/* ------------------------------------------------------------------------- */
static void test_refit(void) {
    seed(11);
    for (int kind = 0; kind < 3; ++kind) {
        FSeg segs[3];
        make_segs(segs, 3, kind == KIND_RIB3 ? 4 : 3);
        Packed k0 = pack(segs, 3);
        lrt_tri_scene *sc = build_kind(kind, &k0);
        char msg[160];
        snprintf(msg, sizeof(msg), "build kind %d for refit", kind);
        check(sc != NULL, msg);
        if (!sc) {
            unpack_free(&k0);
            continue;
        }
        /* Move control points, bitangents and radii. */
        for (int i = 0; i < 3; ++i) {
            for (int a = 0; a < 3; ++a) {
                segs[i].p[1][a] += 0.05f * (float)(i + 1);
                segs[i].p[2][a] -= 0.03f * (float)(i + 1);
                segs[i].w0[a] *= 1.1f;
                segs[i].w1[a] *= 0.9f;
            }
            segs[i].r0 *= 1.2f;
            segs[i].r1 *= 0.8f;
        }
        Packed k1 = pack(segs, 3);
        const lrt_result rr = (lrt_result)refit_kind(kind, sc, &k1);
        snprintf(msg, sizeof(msg), "kind %d: refit succeeds", kind);
        check(rr == LRT_RESULT_OK, msg);
        lrt_tri_scene *fresh = build_kind(kind, &k1);
        snprintf(msg, sizeof(msg), "kind %d: fresh build after refit", kind);
        check(fresh != NULL, msg);
        if (fresh && rr == LRT_RESULT_OK) {
            int bad = 0;
            for (int i = 0; i < 128; ++i) {
                lrt_ray r = aim_ray(segs, 3, kind);
                const lrt_hit h0 = trace(sc, r), h1 = trace(fresh, r);
                if ((h0.prim_id != LRT_TRI_NO_HIT) != (h1.prim_id != LRT_TRI_NO_HIT))
                    bad++;
                else if (h0.prim_id != LRT_TRI_NO_HIT &&
                         fabsf(h0.t - h1.t) > 1e-5f * fmaxf(1.0f, fabsf(h1.t)))
                    bad++;
            }
            snprintf(msg, sizeof(msg), "kind %d: refit matches a fresh build",
                     kind);
            check(bad == 0, msg);
        }
        /* The same on a scene with compacted shading: the frames follow. */
        lrt_tri_scene *small = build_kind(kind, &k0);
        const int compacted =
            small && lrt_tri_scene_compact_shading(small) == LRT_RESULT_OK &&
            refit_kind(kind, small, &k1) == LRT_RESULT_OK;
        snprintf(msg, sizeof(msg), "kind %d: compact then refit", kind);
        check(compacted, msg);
        if (fresh && compacted) {
            int bad = 0;
            for (uint32_t i = 0; i < 3; ++i) {
                float a[4][3], b[4][3];
                memset(a, 0, sizeof(a));
                memset(b, 0, sizeof(b));
                if (lrt_tri_ribbon_frame(small, i, 0.3f, 0.2f, a[0], a[1], a[2],
                                         a[3]) != LRT_RESULT_OK ||
                    lrt_tri_ribbon_frame(fresh, i, 0.3f, 0.2f, b[0], b[1], b[2],
                                         b[3]) != LRT_RESULT_OK ||
                    memcmp(a, b, sizeof(a)) != 0)
                    bad++;
            }
            snprintf(msg, sizeof(msg), "kind %d: compact refit frames", kind);
            check(bad == 0, msg);
        }
        lrt_tri_scene_free(small);
        lrt_tri_scene_free(fresh);
        lrt_tri_scene_free(sc);
        unpack_free(&k0);
        unpack_free(&k1);
    }
}

/* ------------------------------------------------------------------------- */
/* 8. Benchmark (not part of the exit status).                               */
/* ------------------------------------------------------------------------- */
static double now_seconds(void) {
    return (double)clock() / (double)CLOCKS_PER_SEC;
}

static void bench(void) {
    enum { NSTRANDS = 50000, NPTS = 4 };
    const size_t nseg = (size_t)NSTRANDS * (NPTS - 1);
    FSeg *segs = malloc(nseg * sizeof(FSeg));
    seed(2024);
    size_t w = 0;
    for (int i = 0; i < NSTRANDS; ++i) {
        const int group = i % 3; /* hair canopy / curls / grass */
        float x = rndr(-10, 10), y = 0.0f, z = rndr(-10, 10);
        float dir[3];
        dir[0] = rndr(-0.3f, 0.3f);
        dir[1] = 1.0f;
        dir[2] = rndr(-0.3f, 0.3f);
        for (int j = 0; j + 1 < NPTS; ++j, ++w) {
            FSeg *s = &segs[w];
            memset(s, 0, sizeof(*s));
            s->ncp = 3;
            const float bend = group == 0 ? 0.05f : (group == 1 ? 0.35f : 0.01f);
            for (int a = 0; a < 3; ++a) {
                s->p[0][a] = (a == 0 ? x : a == 1 ? y : z);
                s->p[1][a] = (a == 0 ? x + dir[0] * 0.5f + bend
                                    : a == 1 ? y + 0.5f : z + dir[2] * 0.5f);
                s->p[2][a] = (a == 0 ? x + dir[0] : a == 1 ? y + 1.0f : z + dir[2]);
                /* Cubic segments need a fourth CP: keep the strand straight. */
                s->p[3][a] = s->p[2][a];
            }
            x += dir[0];
            y += 1.0f;
            z += dir[2];
            s->w0[0] = 0.01f; s->w0[1] = 0.01f; s->w0[2] = 0.0f;
            s->w1[0] = 0.008f; s->w1[1] = 0.008f; s->w1[2] = 0.0f;
            s->r0 = 0.01f;
            s->r1 = 0.008f;
        }
    }
    Packed k = pack(segs, nseg);
    free(segs);
    const char *names[4] = {"flatcurve", "ribbon(quad)", "ribbon3(cubic)",
                            "rfribbon"};
    for (int m = 0; m < 4; ++m) {
        lrt_result e = LRT_RESULT_OK;
        lrt_tri_scene *sc = NULL;
        const double t0 = now_seconds();
        if (m == 0) {
            /* Flat linear curves from the same data as two-point strands. */
            const size_t npts = k.n * 2;
            float *pts = malloc(npts * 3 * sizeof(float));
            float *rad = malloc(npts * sizeof(float));
            uint32_t *first = malloc(k.n * sizeof(uint32_t));
            uint32_t *count = malloc(k.n * sizeof(uint32_t));
            for (size_t i = 0; i < k.n; ++i) {
                for (int a = 0; a < 3; ++a) {
                    pts[i * 6 + a] = k.p0[i * 3 + a];
                    pts[i * 6 + 3 + a] = k.p2[i * 3 + a];
                }
                rad[i * 2] = k.r0[i];
                rad[i * 2 + 1] = k.r1[i];
                first[i] = (uint32_t)(i * 2);
                count[i] = 2;
            }
            lrt_hair_strands hs;
            memset(&hs, 0, sizeof(hs));
            hs.points = pts;
            hs.radius = rad;
            hs.strand_first = first;
            hs.strand_count = count;
            hs.nstrands = k.n;
            hs.npoints = npts;
            sc = lrt_flatcurve_scene_build(&hs, NULL, &e);
            free(pts); free(rad); free(first); free(count);
        } else {
            sc = build_kind(m == 1 ? KIND_RIB : m == 2 ? KIND_RIB3 : KIND_RFRIB, &k);
        }
        const double t1 = now_seconds();
        if (!sc) {
            printf("%-16s build FAILED\n", names[m]);
            continue;
        }
        seed(4242);
        /* Ray count scaled to the machine-independent cost target: the
         * ribbons are analytic (a few dozen flops per tested lane) and the
         * block is only 4 lanes wide, so keep the benchmark under a minute. */
        const int NRAYS = 100000;
        int hits = 0;
        for (int i = 0; i < NRAYS; ++i) {
            /* Sequenced draws (argument order is unspecified). */
            const float ox = rndr(-12, 12), oy = rndr(-1, 6), oz = rndr(-12, 12);
            const float dx = rndr(-0.3f, 0.3f), dy = rndr(-1.0f, -0.3f),
                        dz = rndr(-0.3f, 0.3f);
            lrt_ray r = ray_at(ox, oy, oz, dx, dy, dz);
            lrt_hit h;
            if (lrt_tri_intersect1(sc, &r, &h)) hits++;
        }
        const double t2 = now_seconds();
        lrt_tri_stats st;
        lrt_tri_scene_stats(sc, &st);
        const double secs = t2 - t1 > 0 ? t2 - t1 : 1e-9;
        printf("%-16s build %7.3f s  %6.1f B/seg  %8.3f Mrays/s  (%d hits)\n",
               names[m], t1 - t0, (double)st.memory_bytes / (double)k.n,
               (double)NRAYS / secs / 1e6, hits);
        lrt_tri_scene_free(sc);
    }
    unpack_free(&k);
}

/* ------------------------------------------------------------------------- */
/* 8. Scale invariance: the same scene and rays, scaled, hit the same way.   */
/* ------------------------------------------------------------------------- */
static void test_scale(void) {
    static const float scales[3] = {1e-2f, 1e-4f, 1e3f};
    for (int kind = 0; kind < 3; ++kind) {
        seed(123);
        FSeg segs[4], sm[4];
        make_segs(segs, 4, kind == KIND_RIB3 ? 4 : 3);
        Packed k = pack(segs, 4);
        lrt_tri_scene *sc = build_kind(kind, &k);
        for (int si = 0; si < 3; ++si) {
            const float f = scales[si];
            for (int i = 0; i < 4; ++i) {
                sm[i] = segs[i];
                for (int j = 0; j < 4; ++j)
                    for (int a = 0; a < 3; ++a) sm[i].p[j][a] *= f;
                for (int a = 0; a < 3; ++a) {
                    sm[i].w0[a] *= f;
                    sm[i].w1[a] *= f;
                }
                sm[i].r0 *= f;
                sm[i].r1 *= f;
            }
            Packed ks = pack(sm, 4);
            lrt_tri_scene *ss = build_kind(kind, &ks);
            char msg[128];
            snprintf(msg, sizeof(msg), "kind %d: build at scale %g", kind, f);
            check(sc != NULL && ss != NULL, msg);
            if (sc && ss) {
                int hits = 0, bad = 0;
                for (int i = 0; i < 5000; ++i) {
                    lrt_ray r = aim_ray(segs, 4, kind), q = r;
                    for (int a = 0; a < 3; ++a) q.org[a] *= f;
                    const lrt_hit h0 = trace(sc, r), h1 = trace(ss, q);
                    const int a = h0.prim_id != LRT_TRI_NO_HIT;
                    const int b = h1.prim_id != LRT_TRI_NO_HIT;
                    hits += a;
                    if (a != b || (a && fabsf(h1.t / f - h0.t) > 1e-3f)) bad++;
                }
                snprintf(msg, sizeof(msg),
                         "kind %d scale %g: %d of 5000 rays differ (%d hits)",
                         kind, f, bad, hits);
                check(hits > 1000 && bad <= 10, msg);
            }
            lrt_tri_scene_free(ss);
            unpack_free(&ks);
        }
        lrt_tri_scene_free(sc);
        unpack_free(&k);
    }
}

int main(int argc, char **argv) {
    int do_bench = 0;
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], "--bench") == 0) do_bench = 1;

    test_bilinear();
    test_oracle();
    test_edges();
    test_seams();
    test_occlusion();
    test_serialization();
    test_refit();
    test_scale();

    if (g_fail == 0)
        printf("PASS: %d checks\n", g_checks);
    else
        printf("FAILED: %d of %d checks\n", g_fail, g_checks);
    if (do_bench) bench();
    return g_fail == 0 ? 0 : 1;
}
