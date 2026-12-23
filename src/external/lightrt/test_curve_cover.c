/* lrt_tri_curve_cover: the covered area against supersampled hits, the BVH walk
 * against scenes of one strand, the three curve storages against each other,
 * and the early end against the full list. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lightrt_c_tri.h"

static unsigned g_seed = 1;
static float rnd(float a, float b) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return a + (b - a) * (float)(g_seed >> 8) / 16777216.0f;
}
static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 20) { printf(__VA_ARGS__); printf("\n"); } } } while (0)

enum { SEG = 8 };

/* Catmull-Rom strands of `spans` spans as control points and as polylines. */
typedef struct strands {
    size_t n, spans;
    float *cv, *pts, *rad;
    unsigned *first, *sf, *sc;
    unsigned char *flags;
} strands;

static void make(strands *s, size_t n, size_t spans, float size, float step, float r) {
    const size_t cps = spans + 3, np = spans * SEG + 1;
    s->n = n;
    s->spans = spans;
    s->cv = malloc(n * cps * 16);
    s->pts = malloc(n * np * 12);
    s->rad = malloc(n * np * 4);
    s->first = malloc(n * spans * 4);
    s->flags = malloc(n * spans);
    s->sf = malloc(n * 4);
    s->sc = malloc(n * 4);
    for (size_t k = 0; k < n; k++) {
        float p[3], d[3];
        for (int a = 0; a < 3; a++) { p[a] = rnd(-size, size); d[a] = rnd(-step, step); }
        for (size_t i = 0; i < cps; i++) {
            float *c = &s->cv[(k * cps + i) * 4];
            for (int a = 0; a < 3; a++) {
                c[a] = p[a];
                d[a] += rnd(-0.4f * step, 0.4f * step);
                p[a] += d[a];
            }
            c[3] = r;
        }
        s->sf[k] = (unsigned)(k * np);
        s->sc[k] = (unsigned)np;
        for (size_t j = 0; j < np; j++) {
            const size_t span = j == np - 1 ? spans - 1 : j / SEG;
            float w[4];
            lrt_cubic_weights(LRT_CUBIC_CATMULL_ROM, (float)(j - span * SEG) / SEG, w);
            for (int a = 0; a < 3; a++) {
                float q = 0.0f;
                for (int m = 0; m < 4; m++) q += w[m] * s->cv[(k * cps + span + (size_t)m) * 4 + (size_t)a];
                s->pts[(k * np + j) * 3 + (size_t)a] = q;
            }
            s->rad[k * np + j] = r;
        }
        for (size_t i = 0; i < spans; i++) {
            s->first[k * spans + i] = (unsigned)(k * cps + i);
            s->flags[k * spans + i] = (unsigned char)((i == 0 ? LRT_CUBIC_START : 0) |
                                                      (i + 1 == spans ? LRT_CUBIC_END : 0));
        }
    }
}
static void drop(strands *s) {
    free(s->cv); free(s->pts); free(s->rad); free(s->first); free(s->flags); free(s->sf); free(s->sc);
}
static lrt_tri_scene *build(const strands *s, int kind, size_t from, size_t n) {
    lrt_result e;
    if (kind == 2) {
        lrt_cubic_curves c;
        memset(&c, 0, sizeof c);
        c.points = s->cv;
        c.npoints = s->n * (s->spans + 3);
        c.span_first = s->first + from * s->spans;
        c.span_flags = s->flags + from * s->spans;
        c.nspans = n * s->spans;
        c.basis = LRT_CUBIC_CATMULL_ROM;
        c.segments = SEG;
        c.min_radius = 1e-6f;
        return lrt_cubic_curve_scene_build(&c, NULL, &e);
    }
    lrt_hair_strands h;
    memset(&h, 0, sizeof h);
    h.points = s->pts;
    h.radius = s->rad;
    h.strand_first = s->sf + from;
    h.strand_count = s->sc + from;
    h.nstrands = n;
    h.npoints = s->n * (s->spans * SEG + 1);
    return kind ? lrt_roundcurve_shared_scene_build(&h, NULL, &e)
                : lrt_roundcurve_scene_build(&h, NULL, &e);
}

/* Orthographic pixels over one strand: covered area against counted hits. */
static void area(float r_px) {
    const int W = 64, SS = 10;
    const float px = 2.0f / (float)W, r = r_px * px;
    double got = 0.0, want = 0.0, err = 0.0;
    for (int k = 0; k < 12; k++) {
        strands s;
        make(&s, 1, 4, 0.2f, 0.12f, r);
        lrt_tri_scene *sc = build(&s, k % 3, 0, 1);
        CHECK(sc, "build");
        if (!sc) return;
        for (int y = 0; y < W; y++)
            for (int x = 0; x < W; x++) {
                lrt_ray q = {{((float)x + 0.5f) * px - 1.0f, ((float)y + 0.5f) * px - 1.0f, -5.0f}, 0.0f,
                             {0.0f, 0.0f, 2.0f}, 1e30f};
                lrt_curve_cover c[8];
                const size_t n = lrt_tri_curve_cover(sc, &q, 0.5f * px, 0.0f, 0.0f, 0.0f, c, 8);
                float left = 1.0f;
                for (size_t i = 0; i < n; i++) left *= 1.0f - c[i].coverage;
                int cnt = 0;
                for (int b = 0; b < SS * SS; b++) {
                    lrt_ray h = q;
                    h.org[0] += (((float)(b % SS) + 0.5f) / (float)SS - 0.5f) * px;
                    h.org[1] += (((float)(b / SS) + 0.5f) / (float)SS - 0.5f) * px;
                    lrt_hit hit;
                    cnt += lrt_tri_intersect1(sc, &h, &hit) != 0;
                }
                const double ref = (double)cnt / (double)(SS * SS);
                got += 1.0 - (double)left;
                want += ref;
                err += ((double)(1.0f - left) - ref) * ((double)(1.0f - left) - ref);
            }
        lrt_tri_scene_free(sc);
        drop(&s);
    }
    printf("radius %.2f px: area %.1f, supersampled %.1f px (%+.2f%%), rms %.4f\n", (double)r_px, got,
           want, 100.0 * (got / want - 1.0), sqrt(err / (12.0 * W * W)));
    CHECK(fabs(got / want - 1.0) < 0.03, "covered area is off at radius %g px", (double)r_px);
}

static int same(const lrt_curve_cover *a, const lrt_curve_cover *b, float tol) {
    return fabsf(a->t - b->t) <= tol * (1.0f + fabsf(b->t)) && fabsf(a->coverage - b->coverage) <= 20.0f * tol;
}

static void walk(void) {
    enum { N = 150, RAYS = 1500, MAXL = 256 };
    strands s;
    make(&s, N, 5, 0.6f, 0.15f, 0.03f);
    lrt_tri_scene *all[3], *one[3][N];
    for (int k = 0; k < 3; k++) {
        all[k] = build(&s, k, 0, N);
        for (size_t i = 0; i < N; i++) one[k][i] = build(&s, k, i, 1);
    }
    size_t layers = 0, cut = 0;
    for (int r = 0; r < RAYS; r++) {
        lrt_ray q;
        const float len = rnd(0.3f, 3.0f);
        float o[3], d[3], dl = 0.0f;
        for (int a = 0; a < 3; a++) { o[a] = rnd(-3, 3); d[a] = rnd(-1, 1) - o[a]; dl += d[a] * d[a]; }
        if (r % 7 == 0) { d[0] = 0.0f; dl = d[1] * d[1] + d[2] * d[2]; }
        for (int a = 0; a < 3; a++) { q.org[a] = o[a]; q.dir[a] = d[a] * len / sqrtf(dl); }
        q.tmin = 0.0f;
        q.tmax = r % 3 ? 1e30f : 4.0f / len;
        const float rad = r % 2 ? 0.0f : rnd(0.001f, 0.05f), spread = rnd(0.0005f, 0.02f) * len;
        const float cap = r % 5 ? 0.0f : 0.02f;
        lrt_curve_cover c[3][MAXL];
        size_t n[3];
        for (int k = 0; k < 3; k++) {
            n[k] = lrt_tri_curve_cover(all[k], &q, rad, spread, cap, 0.0f, c[k], MAXL);
            /* every layer must come from its strand alone */
            size_t m = 0;
            lrt_curve_cover w[MAXL];
            for (size_t i = 0; i < N && m < MAXL; i++) {
                const size_t j = lrt_tri_curve_cover(one[k][i], &q, rad, spread, cap, 0.0f, w + m, MAXL - m);
                for (size_t b = 0; b < j; b++) w[m + b].prim_id += (unsigned)(i * 5 * SEG);
                m += j;
            }
            CHECK(m == n[k], "ray %d kind %d: %zu layers, %zu one by one", r, k, n[k], m);
            for (size_t i = 0; i < n[k]; i++) {
                size_t b = 0;
                while (b < m && w[b].prim_id != c[k][i].prim_id) b++;
                CHECK(b < m && same(&c[k][i], &w[b], 0.0f), "ray %d kind %d: layer %zu differs", r, k, i);
                CHECK(i == 0 || c[k][i].t >= c[k][i - 1].t, "ray %d: not sorted", r);
                CHECK(c[k][i].coverage > 0.0f && c[k][i].coverage <= 1.0f, "ray %d: coverage", r);
            }
        }
        layers += n[0];
        for (int k = 1; k < 3; k++) {
            float a = 1.0f, b = 1.0f;
            for (size_t i = 0; i < n[0]; i++) a *= 1.0f - c[0][i].coverage;
            for (size_t i = 0; i < n[k]; i++) b *= 1.0f - c[k][i].coverage;
            CHECK(fabsf(a - b) < 2e-3f, "ray %d: storage %d covers %g, not %g", r, k, 1.0 - (double)b, 1.0 - (double)a);
        }
        /* The early end drops what lies behind the opaque front: the layers there
         * and the far pieces of slanting strands, each at most 1 - opaque. */
        lrt_curve_cover e[MAXL];
        const size_t ne = lrt_tri_curve_cover(all[r % 3], &q, rad, spread, cap, 0.95f, e, MAXL);
        float cf = 0.0f, ce = 0.0f, lf = 1.0f, le = 1.0f;
        const int k = r % 3;
        for (size_t i = 0; i < n[k]; i++) { cf += lf * c[k][i].coverage * (float)(c[k][i].prim_id % 7) / 6.0f; lf *= 1.0f - c[k][i].coverage; }
        for (size_t i = 0; i < ne; i++) { ce += le * e[i].coverage * (float)(e[i].prim_id % 7) / 6.0f; le *= 1.0f - e[i].coverage; }
        CHECK(fabsf(cf - ce) <= 0.1f, "ray %d: early end %g, full %g", r, (double)ce, (double)cf);
        cut += ne < n[k];
    }
    printf("%zu layers on %d rays; %zu rays ended early\n", layers, RAYS, cut);
    CHECK(layers > 1000 && cut > 20, "the rays test too little");
    for (int k = 0; k < 3; k++) {
        lrt_tri_scene_free(all[k]);
        for (size_t i = 0; i < N; i++) lrt_tri_scene_free(one[k][i]);
    }
    drop(&s);
}

/* More strands on the ray than the query keeps: the nearest must survive. */
static void deep(void) {
    enum { N = 3000 };
    float *p = malloc(N * 6 * sizeof(float));
    unsigned *f = malloc(N * 4), *c = malloc(N * 4);
    for (unsigned i = 0; i < N; i++) {
        const float z = (float)((i * 1709u) % N) * 0.01f;
        const float v[6] = {-1, 0, z, 1, 0, z};
        memcpy(p + i * 6, v, sizeof v);
        f[i] = i * 2;
        c[i] = 2;
    }
    lrt_hair_strands h = {p, NULL, 1e-5f, f, c, N, N * 2};
    lrt_result e;
    lrt_tri_scene *s = lrt_roundcurve_scene_build(&h, NULL, &e);
    lrt_ray q = {{0, 0, -1}, 0.0f, {0, 0, 1}, 1e30f};
    lrt_curve_cover o[200];
    const size_t n = lrt_tri_curve_cover(s, &q, 0.01f, 0.0f, 0.0f, 0.99f, o, 200);
    CHECK(n == 200, "deep: %zu layers", n);
    for (size_t i = 0; i < n; i++)
        CHECK(fabsf(o[i].t - (1.0f + 0.01f * (float)i)) < 1e-4f, "deep: layer %zu at %g", i, (double)o[i].t);
    CHECK(lrt_tri_curve_cover(s, &q, 0.0f, 0.0f, 0.0f, 0.99f, o, 200) == 0, "zero width");
    lrt_tri_scene_free(s);
    free(p); free(f); free(c);
}

int main(void) {
    area(0.25f);
    area(0.5f);
    area(1.0f);
    area(4.0f);
    walk();
    deep();
    printf(g_bad ? "%d FAILED\n" : "ok\n", g_bad);
    return g_bad != 0;
}
