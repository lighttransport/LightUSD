/* Render-time cubic spans (lrt_cubic_curve_scene_build) and shared strand points
 * (lrt_roundcurve_shared_scene_build) against the same curves stored as
 * round-linear segments, and compacted shading against the default. */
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

enum { STRANDS = 60, RAYS = 4000 };
static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 10) { printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* One scene pair: hits, occlusion, segment data and tessellation must agree. */
static void run(int basis, unsigned n, int span_radii, int threads) {
    const int step = basis == LRT_CUBIC_BEZIER ? 3 : 1;
    float *cv = NULL, *rad = NULL, *pts = NULL, *pr = NULL;
    unsigned *first = NULL, *sf = NULL, *sc = NULL;
    unsigned char *flags = NULL;
    size_t ncv = 0, ns = 0, np = 0;
    const size_t max_spans = STRANDS * 8;
    cv = malloc((max_spans * 3 + STRANDS * 4) * 4 * sizeof(float));
    rad = malloc(max_spans * 2 * sizeof(float));
    first = malloc(max_spans * sizeof(unsigned));
    flags = malloc(max_spans);
    pts = malloc((max_spans * n + STRANDS) * 3 * sizeof(float));
    pr = malloc((max_spans * n + STRANDS) * sizeof(float));
    sf = malloc(STRANDS * sizeof(unsigned));
    sc = malloc(STRANDS * sizeof(unsigned));
    for (int k = 0; k < STRANDS; k++) {
        const int spans = 1 + k % 8;
        const int c = spans * step + 4 - step;
        float p[3] = {rnd(-1, 1), rnd(-1, 1), rnd(-1, 1)};
        const size_t cv0 = ncv;
        for (int i = 0; i < c; i++, ncv++) {
            for (int a = 0; a < 3; a++) cv[ncv * 4 + (size_t)a] = p[a] += rnd(-0.15f, 0.15f);
            cv[ncv * 4 + 3] = rnd(-0.005f, 0.04f); /* some are under min_radius */
        }
        sf[k] = (unsigned)np;
        float r0 = rnd(0.002f, 0.03f);
        for (int s = 0; s < spans; s++, ns++) {
            first[ns] = (unsigned)(cv0 + (size_t)(s * step));
            flags[ns] = (unsigned char)((s == 0 ? LRT_CUBIC_START : 0) |
                                        (s + 1 == spans ? LRT_CUBIC_END : 0));
            const float r1 = rnd(0.002f, 0.03f);
            rad[ns * 2] = r0; rad[ns * 2 + 1] = r1;
            for (unsigned j = s ? 1 : 0; j <= n; j++, np++) {
                const float t = (float)j / (float)n;
                float w[4], q[4] = {0, 0, 0, 0};
                lrt_cubic_weights(basis, t, w);
                for (int m = 0; m < 4; m++)
                    for (int a = 0; a < 4; a++)
                        q[a] += w[m] * cv[(first[ns] + (unsigned)m) * 4 + (unsigned)a];
                if (span_radii) q[3] = r0 * (1.0f - t) + r1 * t;
                memcpy(&pts[np * 3], q, 12);
                pr[np] = q[3] > 0.001f ? q[3] : 0.001f;
            }
            r0 = r1;
        }
        sc[k] = (unsigned)np - sf[k];
    }
    lrt_tri_build_options o;
    memset(&o, 0, sizeof(o));
    o.num_threads = (unsigned)threads;
    if (n == 5) o.quality = LRT_TRI_BUILD_FAST;
    lrt_hair_strands h;
    memset(&h, 0, sizeof(h));
    h.points = pts; h.radius = pr; h.strand_first = sf; h.strand_count = sc;
    h.nstrands = STRANDS; h.npoints = np;
    lrt_cubic_curves c;
    memset(&c, 0, sizeof(c));
    c.points = cv; c.npoints = ncv; c.span_first = first; c.span_flags = flags;
    c.span_radii = span_radii ? rad : NULL; c.nspans = ns; c.basis = basis;
    c.segments = n; c.min_radius = 0.001f;
    lrt_result err = LRT_RESULT_OK;
    lrt_tri_scene *a = lrt_roundcurve_scene_build(&h, &o, &err);
    lrt_tri_scene *b = lrt_cubic_curve_scene_build(&c, &o, &err);
    lrt_tri_scene *e = lrt_roundcurve_shared_scene_build(&h, &o, &err);
    CHECK(a && b && e, "build failed (%d)", (int)err);
    if (!a || !b || !e) return;
    unsigned hits = 0, far = 0;
    for (int i = 0; i < RAYS; i++) {
        lrt_ray r;
        const size_t ip = (size_t)(rnd(0, 0.9999f) * (float)np);
        const float *aim = &pts[ip * 3];
        for (int k = 0; k < 3; k++) {
            r.org[k] = i % 3 ? rnd(-3, 3) : rnd(-1, 1);
            r.dir[k] = aim[k] + rnd(-0.03f, 0.03f) - r.org[k];
        }
        if (i % 4 == 1) {
            /* along the outline, where skipping segments too eagerly shows */
            const float d[3] = {aim[0] - r.org[0], aim[1] - r.org[1], aim[2] - r.org[2]};
            const float x[3] = {rnd(-1, 1), rnd(-1, 1), rnd(-1, 1)};
            const float g[3] = {x[1] * d[2] - x[2] * d[1], x[2] * d[0] - x[0] * d[2],
                                x[0] * d[1] - x[1] * d[0]};
            const float l = sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
            const float reach = pr[ip] * rnd(0.98f, 1.002f) / (l > 0.0f ? l : 1.0f);
            for (int k = 0; k < 3; k++) r.dir[k] = d[k] + g[k] * reach;
        }
        r.tmin = 0.0f; r.tmax = i % 5 ? 1e30f : 1.0f;
        lrt_hit x, y;
        const int hx = lrt_tri_intersect1(a, &r, &x), hy = lrt_tri_intersect1(b, &r, &y);
        CHECK(hx == hy, "basis %d n %u: hit %d vs %d", basis, n, hx, hy);
        CHECK(lrt_tri_occluded1(a, &r) == lrt_tri_occluded1(b, &r), "occlusion differs");
        CHECK(lrt_tri_occluded1(b, &r) == hy, "occlusion and closest hit disagree");
        /* shared points: the same tree, so the very same hit */
        lrt_hit z;
        const int hz = lrt_tri_intersect1(e, &r, &z);
        CHECK(hz == hx && lrt_tri_occluded1(e, &r) == hx, "shared points: hit %d vs %d", hz, hx);
        CHECK(!hx || (z.t == x.t && z.u == x.u && z.prim_id == x.prim_id),
              "shared points: segment %u t %.9g vs %u %.9g", z.prim_id, (double)z.t,
              x.prim_id, (double)x.t);
        if (!hx || !hy) continue;
        hits++;
        CHECK(x.t == y.t, "basis %d n %u: t %.9g vs %.9g", basis, n, (double)x.t, (double)y.t);
        /* two segments can share a joint point at exactly the same distance */
        CHECK(x.prim_id == y.prim_id || x.t == y.t, "prim %u vs %u", x.prim_id, y.prim_id);
        far += x.prim_id != y.prim_id;
        CHECK(x.prim_id != y.prim_id || x.u == y.u, "u %.9g vs %.9g", (double)x.u, (double)y.u);
    }
    CHECK(hits > RAYS / 4, "too few hits: %u", hits);
    CHECK(far <= hits / 100, "%u of %u hits on another segment", far, hits);
    /* segment data: default, compacted and render-time */
    lrt_tri_scene *d = lrt_roundcurve_scene_build(&h, &o, &err);
    CHECK(d && lrt_tri_scene_compact_shading(d) == LRT_RESULT_OK, "compact shading failed");
    for (unsigned i = 0; d && i < (unsigned)(ns * n); i++) {
        float v[4][8], f[4][12] = {{0}};
        lrt_tri_scene *sc3[4] = {a, b, d, e};
        for (int k = 0; k < 4; k++) {
            CHECK(lrt_tri_curve_segment(sc3[k], i, v[k], v[k] + 3, v[k] + 6, v[k] + 7) ==
                      LRT_RESULT_OK, "no segment %u", i);
            CHECK(lrt_tri_curve_frame(sc3[k], i, 0.3f, f[k], f[k] + 3, f[k] + 6) ==
                      LRT_RESULT_OK, "no frame %u", i);
        }
        CHECK(!memcmp(v[0], v[1], sizeof(v[0])), "segment %u differs", i);
        CHECK(!memcmp(v[0], v[2], sizeof(v[0])), "compacted segment %u differs", i);
        CHECK(!memcmp(v[0], v[3], sizeof(v[0])) && !memcmp(f[0], f[3], 9 * sizeof(float)),
              "shared-point segment %u differs", i);
        CHECK(!memcmp(f[0], f[1], 9 * sizeof(float)) && !memcmp(f[0], f[2], 9 * sizeof(float)),
              "frame %u differs", i);
    }
    const unsigned over = (unsigned)(ns * n);
    float t0[3], t1[3];
    CHECK(lrt_tri_curve_segment(b, over, t0, t1, NULL, NULL) != LRT_RESULT_OK, "id past the end");
    CHECK(lrt_tri_curve_segment(e, over, t0, t1, NULL, NULL) != LRT_RESULT_OK, "id past the end");
    CHECK(lrt_tri_curve_tessellate_bound(a, 6) == lrt_tri_curve_tessellate_bound(e, 6),
          "tessellation bound differs");
    CHECK(lrt_tri_curve_tessellate_bound(a, 6) == lrt_tri_curve_tessellate_bound(b, 6),
          "tessellation bound differs");
    size_t ma[3], mb[3], me[3];
    lrt_tri_scene_memory(e, &me[0], &me[1], &me[2]);
    lrt_tri_scene_memory(a, &ma[0], &ma[1], &ma[2]);
    lrt_tri_scene_memory(b, &mb[0], &mb[1], &mb[2]);
    if (basis == LRT_CUBIC_BSPLINE && n == 8)
        printf("  %u-segment spans, bytes per span: %zu stored, %zu shared points, %zu control points\n",
               n, (ma[0] + ma[1] + ma[2]) / ns, (me[0] + me[1] + me[2]) / ns,
               (mb[0] + mb[1] + mb[2]) / ns);
    lrt_tri_scene_free(a); lrt_tri_scene_free(b); lrt_tri_scene_free(d); lrt_tri_scene_free(e);
    /* bad input */
    c.span_flags = (const unsigned char *)memset(flags, 0, ns);
    CHECK(!lrt_cubic_curve_scene_build(&c, &o, &err), "accepted strands without ends");
    free(cv); free(rad); free(pts); free(pr); free(first); free(sf); free(sc); free(flags);
}

int main(void) {
    const unsigned ns[] = {1, 2, 3, 4, 5, 8, 13, 40};
    for (int basis = 0; basis < 3; basis++)
        for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++)
            for (int m = 0; m < 2; m++) run(basis, ns[i], m, 1 + (int)(i % 3));
    printf("%s: %d failure(s)\n", g_bad ? "FAIL" : "PASS", g_bad);
    return g_bad != 0;
}
