/* SPDX-License-Identifier: Apache-2.0
 * lrt_tlas_build_placements (borrowed placements, inverses made per ray) must
 * give the very hits of lrt_tlas_build (copied instances). */
#include "lightrt_c_tri.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 10) { printf(__VA_ARGS__); printf("\n"); } } } while (0)
static unsigned g_seed = 1;
static float rnd(float a, float b) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return a + (b - a) * (float)(g_seed >> 8) / 16777216.0f;
}

static void run(size_t n, unsigned threads, lrt_tri_scene *const blas[3]) {
    lrt_placement *p = (lrt_placement *)malloc(n * sizeof(*p));
    lrt_instance *in = (lrt_instance *)malloc(n * sizeof(*in));
    if (!p || !in) abort();
    const float spread = cbrtf((float)n);
    for (size_t i = 0; i < n; i++) {
        p[i].blas_id = i % 3 == 1 ? 2u : 0u; /* 1 is an empty slot */
        for (int k = 0; k < 12; k++)
            p[i].obj2world[k] = k % 4 == 3 ? rnd(-spread, spread) : rnd(-0.8f, 0.8f);
        if (i % 17 == 5) memset(&p[i].obj2world[4], 0, 3 * sizeof(float)); /* singular */
        in[i].blas_id = p[i].blas_id;
        memcpy(in[i].obj2world, p[i].obj2world, sizeof(p[i].obj2world));
        in[i].instance_id = (uint32_t)i;
        in[i].mask = 0xFFFFFFFFu;
    }
    lrt_tri_build_options o;
    memset(&o, 0, sizeof(o));
    o.num_threads = threads;
    lrt_result err = LRT_RESULT_OK;
    lrt_tlas *a = lrt_tlas_build(blas, 3, in, n, &o, &err);
    lrt_tlas *b = lrt_tlas_build_placements(blas, 3, p, n, &o, &err);
    CHECK(a && b, "build failed (%d)", (int)err);
    unsigned hits = 0;
    for (int i = 0; a && b && i < 20000; i++) {
        lrt_ray r;
        const float *aim = p[(size_t)rnd(0, (float)n) % n].obj2world;
        for (int k = 0; k < 3; k++) {
            r.org[k] = rnd(-2 * spread, 2 * spread);
            r.dir[k] = aim[k * 4 + 3] + rnd(-0.5f, 0.5f) - r.org[k];
        }
        r.tmin = 0.0f;
        r.tmax = i % 5 ? 1e30f : 0.9f;
        const uint32_t mask = i % 7 ? 0xFFFFFFFFu : i % 2 ? 4u : 0u;
        lrt_tlas_hit x, y;
        memset(&x, 0, sizeof(x));
        memset(&y, 0, sizeof(y));
        const int hx = lrt_tlas_intersect1(a, &r, mask, &x);
        const int hy = lrt_tlas_intersect1(b, &r, mask, &y);
        CHECK(hx == hy && !memcmp(&x, &y, sizeof(x)), "ray %d: %d %g inst %u vs %d %g inst %u",
              i, hx, (double)x.t, x.inst_id, hy, (double)y.t, y.inst_id);
        CHECK(lrt_tlas_occluded1(a, &r, mask) == lrt_tlas_occluded1(b, &r, mask), "occlusion");
        hits += (unsigned)hx;
    }
    CHECK(hits > 2000, "too few hits: %u", hits);
    size_t na = 0, ia = 0, nb = 0, ib = 0;
    lrt_tlas_memory(a, &na, &ia);
    lrt_tlas_memory(b, &nb, &ib);
    CHECK(na == nb && ib <= 4 * n && ia >= 100 * n, "memory %zu+%zu vs %zu+%zu", na, ia, nb, ib);
    CHECK(lrt_tlas_refit(b, in, n) != LRT_RESULT_OK, "refit accepted borrowed placements");
    lrt_tlas_free(a);
    lrt_tlas_free(b);
    p[n / 2].blas_id = 1;
    CHECK(!lrt_tlas_build_placements(blas, 3, p, n, &o, &err), "accepted an empty BLAS slot");
    p[n / 2].blas_id = 3;
    CHECK(!lrt_tlas_build_placements(blas, 3, p, n, &o, &err), "accepted a BLAS out of range");
    CHECK(!lrt_tlas_build_placements(blas, 3, p, 0, &o, &err), "accepted no placements");
    free(p);
    free(in);
}

int main(void) {
    float *v = (float *)malloc(400 * 9 * sizeof(float));
    if (!v) abort();
    for (int t = 0; t < 400; t++) {
        const float c[3] = {rnd(-0.6f, 0.6f), rnd(-0.6f, 0.6f), rnd(-0.6f, 0.6f)};
        for (int k = 0; k < 9; k++) v[t * 9 + k] = c[k % 3] + rnd(-0.2f, 0.2f);
    }
    lrt_result err = LRT_RESULT_OK;
    lrt_tri_scene *s0 = lrt_tri_scene_build(v, 300, NULL, &err);
    lrt_tri_scene *s2 = lrt_tri_scene_build(v + 300 * 9, 100, NULL, &err);
    CHECK(s0 && s2, "BLAS build failed");
    lrt_tri_scene *const blas[3] = {s0, NULL, s2};
    if (s0 && s2) {
        run(1, 1, blas);
        run(40, 1, blas);
        run(5000, 1, blas);
        run(20000, 4, blas); /* the parallel build */
    }
    lrt_tri_scene_free(s0);
    lrt_tri_scene_free(s2);
    free(v);
    printf("%s: %d failure(s)\n", g_bad ? "FAIL" : "PASS", g_bad);
    return g_bad != 0;
}
