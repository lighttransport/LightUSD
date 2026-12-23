/* light_volume.h - LightVolume (EXT-007): absorbing, scattering and emitting media on sparse
 * grids, for the CPU and CUDA path tracers; spectral_pt/vk/spt_volume.glsl is its GLSL port.
 *
 * A volume is a density grid times spectral coefficients, plus an optional field of hot soot (its
 * own grid) that absorbs and emits as a black body. All volumes along a ray are followed at once:
 * the brick tree of each field (tinyvdb_bricks_device.h) bounds the field on the cell the ray is
 * in, the sum of the bounds is the majorant, and empty space costs one step per 128^3 node.
 *
 * lv_track: null-collision tracking of three wavelengths (or R, G, B) at one majorant. A tentative
 * collision scatters with probability p = sum T s / sum T (s + n), s the scattering and n the null
 * coefficient of each lane, and every lane is weighted by its own s or n over the common
 * probability; absorption is a weight, never an event. Emission is added at every tentative
 * collision. Three lanes of one path are weighted by the probability that all of them would have
 * used, so no lane's weight is unbounded where another absorbs (Kutz et al. 2017, Miller et al.
 * 2019).
 * lv_transmittance: ratio tracking.
 * lv_flame_sample: a point of what glows (soot, or a density with its own emission), a cell of a
 * brick in proportion to its light and a uniform point in it, for light sampling. A point is found
 * that way with density dens(cell) r^2 per solid angle and length, and by a ray that meets it with density
 * pdf k, k the bound of its field's extinction, about the rate of tentative collisions there. The
 * sample is returned as radiance e / k at density dens(cell) r^2 / k, so that the caller weights it
 * against pdf like any other light; lv_track gives what rays collect the rest of the weight. Any k
 * that both compute alike keeps the sum exact.
 *
 * Coefficients are per world unit, ray directions have unit length. */
#ifndef LIGHT_VOLUME_H_
#define LIGHT_VOLUME_H_

#include <math.h>
#include <stdint.h>

#include "tinyvdb_bricks_device.h"

#ifndef LV_FN
#ifdef __CUDACC__
#define LV_FN static __host__ __device__ inline
#else
#define LV_FN static inline
#endif
#endif

#define LV_MAX 8          /* volumes */
#define LV_BB_REF 2000.0f /* K: a black body at this temperature has luminance 1 at emission 1 */

typedef struct {
    tvdb_bricks_view g;
    float w2i[12]; /* world to the grid's index space, 3x4 */
    float i2w[12];
    const float *dens; /* the density per world volume of flame samples; null: none. First, for each child of the
                        * nodes, which group of cells^3 values is its own, 0: none; then the groups, x fastest */
    int cells;         /* 1, 2 or 4 per axis of a child, a brick or a constant */
} LvField;

typedef struct {
    LvField rho, soot, temp; /* view.bits == 0: absent */
    int temp_is_soot;        /* the temperature is read from the soot field's grid */
    float t_scale, t_off;    /* kelvin = t_off + t_scale * value */
    float g0, g1, gw;        /* phase: (1 - gw) HG(g0) + gw HG(g1) */
    float bb;                /* factor on the black body's radiance */
    float soot_max;          /* soot grid's value of full soot: soot = min(value / soot_max, 1) */
} LvVolume;

/* What one path sees of a volume: per lane, for density 1 and for full soot. */
typedef struct {
    float st[3], ss[3]; /* extinction, scattering */
    float em[3];        /* own emission, radiance per length */
    float ks[3];        /* soot absorption */
} LvLanes;

typedef struct { float cdf; int lo[3]; uint32_t src; } LvFlame; /* a cell that glows, from voxel lo on; src: 2 volume + (1: soot, 0: density) */

typedef struct {
    LvVolume v[LV_MAX];
    int n;
    uint32_t nflame;
    const LvFlame *flame;
    /* emitted radiance of a black body: spectral when bb is 0, else a table of 3 values per
     * bb_step kelvin (RGB rendering) */
    const float *bb;
    int bb_n;
    float bb_step;
    float bb_norm; /* spectral: lv_planck(nm, T) * bb_norm */
} LvScene;

typedef struct { uint64_t state, inc; } LvRng; /* pcg32 */

LV_FN uint32_t lv_u32(LvRng *r) {
    const uint64_t s = r->state;
    r->state = s * 6364136223846793005ull + r->inc;
    const uint32_t x = (uint32_t)(((s >> 18u) ^ s) >> 27u), k = (uint32_t)(s >> 59u);
    return (x >> k) | (x << ((32u - k) & 31u));
}
LV_FN float lv_rnd(LvRng *r) { return (float)(lv_u32(r) >> 8) * (1.0f / 16777216.0f); } /* [0, 1) */
LV_FN void lv_seed(LvRng *r, uint32_t a, uint32_t b) {
    r->state = 0u;
    r->inc = ((uint64_t)b << 1u) | 1u;
    lv_u32(r);
    r->state += (((uint64_t)a) << 32) ^ 0x853c49e6748fea9bull;
    lv_u32(r);
}

/* The optical depth at the majorant to the next tentative collision. It is drawn once and spent across
 * cells, so that a cell more or less, by rounding at a face, does not shift the random numbers. */
LV_FN float lv_free_path(LvRng *r) { return -logf(1.0f - lv_rnd(r)); }

LV_FN float lv_max3(const float a[3]) { return fmaxf(a[0], fmaxf(a[1], a[2])); }

/* ---- phase function ---------------------------------------------------------------------- */
LV_FN float lv_hg(float g, float c) { /* c: cosine between the directions of travel */
    const float q = fmaxf(1.0f + g * g - 2.0f * g * c, 1e-7f);
    return (1.0f - g * g) / (4.0f * 3.14159265358979f * q * sqrtf(q));
}
LV_FN float lv_phase(const LvVolume *v, float c) {
    return (1.0f - v->gw) * lv_hg(v->g0, c) + v->gw * lv_hg(v->g1, c);
}
/* New direction of travel for one along d; returns its density, equal to the phase function. */
LV_FN float lv_phase_sample(const LvVolume *v, const float d[3], float u0, float u1, float u2, float w[3]) {
    const float g = u0 < v->gw ? v->g1 : v->g0;
    float c;
    if (fabsf(g) < 1e-3f) c = 1.0f - 2.0f * u1;
    else {
        const float s = (1.0f - g * g) / (1.0f + g - 2.0f * g * u1);
        c = (1.0f + g * g - s * s) / (2.0f * g);
    }
    c = fminf(fmaxf(c, -1.0f), 1.0f);
    const float r = sqrtf(fmaxf(0.0f, 1.0f - c * c)), ph = 2.0f * 3.14159265358979f * u2;
    /* Duff et al. 2017 */
    const float sg = d[2] < 0.0f ? -1.0f : 1.0f, a = -1.0f / (sg + d[2]), b = d[0] * d[1] * a;
    const float tx[3] = {1.0f + sg * d[0] * d[0] * a, sg * b, -sg * d[0]};
    const float ty[3] = {b, sg + d[1] * d[1] * a, -d[1]};
    const float x = r * cosf(ph), y = r * sinf(ph);
    for (int k = 0; k < 3; k++) w[k] = x * tx[k] + y * ty[k] + c * d[k];
    return lv_phase(v, c);
}

/* ---- emission ---------------------------------------------------------------------------- */
LV_FN float lv_planck(float nm, float kelvin) { /* relative spectral radiance */
    const float x = 1.4387769e7f / (nm * kelvin);
    if (!(x < 80.0f)) return 0.0f;
    const float l = 560.0f / nm, l2 = l * l;
    return l2 * l2 * l / (expf(x) - 1.0f);
}
LV_FN void lv_blackbody(const LvScene *s, const float nm[3], float kelvin, float B[3]) {
    B[0] = B[1] = B[2] = 0.0f;
    if (!(kelvin > 0.0f)) return;
    if (!s->bb) {
        for (int j = 0; j < 3; j++) B[j] = nm[j] > 0.0f ? s->bb_norm * lv_planck(nm[j], kelvin) : 0.0f;
        return;
    }
    float x = kelvin / s->bb_step;
    x = fminf(x, (float)(s->bb_n - 1) - 1e-3f);
    const int i = (int)x;
    const float f = x - (float)i;
    for (int j = 0; j < 3; j++) B[j] = s->bb[3 * i + j] * (1.0f - f) + s->bb[3 * i + 3 + j] * f;
}

/* ---- fields along a ray ------------------------------------------------------------------ */
typedef struct {
    float o[3], d[3], t0, t1; /* the ray in index space, and where it is in the grid's box */
    tvdb_bricks_cell c;
} LvWalk;

LV_FN int lv_present(const LvField *f) { return f->g.bits != 0u; }
LV_FN void lv_to_index(const LvField *f, const float o[3], const float d[3], float io[3], float id[3]) {
    const float *m = f->w2i;
    for (int a = 0; a < 3; a++) {
        io[a] = m[4 * a] * o[0] + m[4 * a + 1] * o[1] + m[4 * a + 2] * o[2] + m[4 * a + 3];
        id[a] = m[4 * a] * d[0] + m[4 * a + 1] * d[1] + m[4 * a + 2] * d[2];
    }
}
LV_FN int lv_walk_start(const LvField *f, const float o[3], const float d[3], float tmax, LvWalk *w) {
    w->t0 = 0.0f;
    w->t1 = tmax;
    w->c.t1 = -1.0f;
    if (lv_present(f)) {
        lv_to_index(f, o, d, w->o, w->d);
        if (tvdb_bricks_clip(&f->g, w->o, w->d, &w->t0, &w->t1)) return 1;
    }
    w->t0 = w->t1 = 3.0e38f; /* never entered */
    return 0;
}
/* Largest value on [t, *end], *end brought in to where the bound changes. */
LV_FN float lv_walk_bound(const LvField *f, LvWalk *w, float t, float *end) {
    if (t < w->t0) { if (w->t0 < *end) *end = w->t0; return 0.0f; }
    if (t >= w->t1) return 0.0f;
    if (!(t < w->c.t1)) tvdb_bricks_step(&f->g, w->o, w->d, t, &w->c);
    const float e = w->c.t1 < w->t1 ? w->c.t1 : w->t1;
    if (e < *end) *end = e;
    return w->c.bound;
}
LV_FN float lv_walk_value(const LvField *f, const LvWalk *w, float t) {
    if (t < w->t0 || t >= w->t1 || !(w->c.bound > 0.0f)) return 0.0f;
    const float x[3] = {w->o[0] + t * w->d[0], w->o[1] + t * w->d[1], w->o[2] + t * w->d[2]};
    return tvdb_bricks_eval(&f->g, &w->c, x);
}
LV_FN float lv_field_at(const LvField *f, const float p[3]) {
    const float z[3] = {0.0f, 0.0f, 0.0f};
    float x[3], u[3];
    lv_to_index(f, p, z, x, u);
    return tvdb_bricks_sample(&f->g, x);
}
LV_FN float lv_soot(const LvVolume *v, float value) {
    const float x = value / v->soot_max;
    return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f;
}

typedef struct { LvWalk rho[LV_MAX], soot[LV_MAX]; } LvState;

/* 0 if the ray meets no volume; else *t0 and *t1 bound where it can. */
LV_FN int lv_begin(const LvScene *s, const float o[3], const float d[3], float tmax, LvState *w, float *t0, float *t1) {
    *t0 = 3.0e38f;
    *t1 = 0.0f;
    for (int i = 0; i < s->n; i++) {
        if (lv_walk_start(&s->v[i].rho, o, d, tmax, &w->rho[i])) { *t0 = fminf(*t0, w->rho[i].t0); *t1 = fmaxf(*t1, w->rho[i].t1); }
        if (lv_walk_start(&s->v[i].soot, o, d, tmax, &w->soot[i])) { *t0 = fminf(*t0, w->soot[i].t0); *t1 = fmaxf(*t1, w->soot[i].t1); }
    }
    return *t0 < *t1;
}
/* A density's part of the majorant. */
LV_FN float lv_rate(const LvLanes *L, float a) {
    return a * fmaxf(lv_max3(L->st), lv_max3(L->em) > 0.0f ? 1e-3f * lv_max3(L->em) : 0.0f);
}
/* Majorant of the extinction of every lane on [t, *end). */
LV_FN float lv_majorant(const LvScene *s, const LvLanes *L, LvState *w, float t, float *end) {
    float M = 0.0f;
    for (int i = 0; i < s->n; i++) {
        const LvVolume *v = &s->v[i];
        const float a = lv_walk_bound(&v->rho, &w->rho[i], t, end);
        const float b = lv_walk_bound(&v->soot, &w->soot[i], t, end);
        if (a > 0.0f) M += lv_rate(&L[i], a);
        if (b > 0.0f) M += lv_soot(v, b) * lv_max3(L[i].ks);
    }
    return M * (1.0f + 1e-6f);
}

LV_FN int lv_roulette(float T[3], LvRng *r) {
    const float m = lv_max3(T);
    if (m >= 0.05f) return 1;
    const float q = m * 10.0f;
    if (!(lv_rnd(r) < q)) return 0;
    for (int j = 0; j < 3; j++) T[j] /= q;
    return 1;
}

#define LV_PASS 0    /* the ray reached tmax or left the volumes; T is its weight */
#define LV_SCATTER 1 /* it scatters at *t in volume *vol */
#define LV_END 2     /* absorbed */

/* Where dens has the group number of the child that holds voxel lo; NONE in a node without children. */
LV_FN uint32_t lv_group(const LvField *f, const int lo[3]) {
    const uint32_t node = f->g.top[(lo[0] >> 7) + f->g.dim[0] * ((lo[1] >> 7) + f->g.dim[1] * (lo[2] >> 7))];
    if (node == TVDB_BRICKS_NONE) return node;
    return node * 4096u + (uint32_t)((lo[0] >> 3 & 15) + 16 * ((lo[1] >> 3 & 15) + 16 * (lo[2] >> 3 & 15)));
}
/* The flame samples' density in cell i of the child that holds voxel lo. */
LV_FN float lv_flame_density(const LvField *f, const int lo[3], const int i[3]) {
    const uint32_t k = lv_group(f, lo), n = (uint32_t)f->cells;
    if (k == TVDB_BRICKS_NONE) return 0.0f;
    const uint32_t g = (uint32_t)f->dens[k];
    return g ? f->dens[((g * n + (uint32_t)i[2]) * n + (uint32_t)i[1]) * n + (uint32_t)i[0]] : 0.0f;
}
/* The weight of light that a ray collects where a flame sample could have found it. */
LV_FN float lv_flame_weight(const LvField *f, const LvWalk *w, float k, float pf, float r) {
    if (!(pf > 0.0f) || !f->dens) return 1.0f;
    int i[3];
    for (int a = 0; a < 3; a++) {
        const int x = (int)((w->o[a] + r * w->d[a] - (float)w->c.lo[a]) * 0.125f * (float)f->cells);
        i[a] = x < 0 ? 0 : x >= f->cells ? f->cells - 1 : x;
    }
    const float q = pf * lv_flame_density(f, w->c.lo, i) * r * r / k;
    return 1.0f / (1.0f + q * q);
}

/* Follows the ray from o to o + tmax d. T: the path's throughput, updated; add: emitted light
 * collected on the way, throughput included. pf: at o a flame was sampled with probability P and the
 * ray's direction with density pdf: P / pdf; 0: only the ray finds flames. */
LV_FN int lv_track(const LvScene *s, const LvLanes *L, const float nm[3], const float o[3], const float d[3],
                   float tmax, float pf, float T[3], float add[3], LvRng *r, float *t_out, int *vol) {
    LvState w;
    float t, t1;
    if (!lv_begin(s, o, d, tmax, &w, &t, &t1)) return LV_PASS;
    float tau = lv_free_path(r);
    for (uint32_t it = 0u; t < t1 && it < (1u << 22); it++) {
        float end = t1;
        const float M = lv_majorant(s, L, &w, t, &end);
        if (!(end > t)) end = nextafterf(t, 3.0e38f);
        if (!(M > 0.0f)) { t = end; continue; }
        if (!(t + tau / M < end)) { tau = fmaxf(tau - M * (end - t), 0.0f); t = end; continue; }
        t += tau / M;
        tau = lv_free_path(r);
        float st[3] = {0.0f, 0.0f, 0.0f}, ss[3] = {0.0f, 0.0f, 0.0f}, sv[LV_MAX];
        for (int i = 0; i < s->n; i++) {
            const LvVolume *v = &s->v[i];
            const float a = lv_walk_value(&v->rho, &w.rho[i], t);
            float b = lv_walk_value(&v->soot, &w.soot[i], t);
            sv[i] = 0.0f;
            const float wa = a > 0.0f && lv_max3(L[i].em) > 0.0f ? lv_flame_weight(&v->rho, &w.rho[i], lv_rate(&L[i], w.rho[i].c.bound), pf, t) : 1.0f;
            for (int j = 0; j < 3; j++) {
                st[j] += a * L[i].st[j];
                ss[j] += a * L[i].ss[j];
                sv[i] += T[j] * a * L[i].ss[j];
                add[j] += wa * T[j] * a * L[i].em[j] / M;
            }
            if (b > 0.0f && lv_max3(L[i].ks) > 0.0f) {
                float k = b, B[3];
                if (!v->temp_is_soot) {
                    const float p[3] = {o[0] + t * d[0], o[1] + t * d[1], o[2] + t * d[2]};
                    k = lv_present(&v->temp) ? lv_field_at(&v->temp, p) : 0.0f;
                }
                b = lv_soot(v, b);
                lv_blackbody(s, nm, v->t_off + v->t_scale * k, B);
                const float wb = lv_flame_weight(&v->soot, &w.soot[i], lv_soot(v, w.soot[i].c.bound) * lv_max3(L[i].ks), pf, t);
                for (int j = 0; j < 3; j++) {
                    st[j] += b * L[i].ks[j];
                    add[j] += wb * T[j] * b * L[i].ks[j] * v->bb * B[j] / M;
                }
            }
        }
        float ps = 0.0f, pn = 0.0f, n[3];
        for (int j = 0; j < 3; j++) {
            n[j] = fmaxf(M - st[j], 0.0f);
            ps += T[j] * ss[j];
            pn += T[j] * n[j];
        }
        if (!(ps + pn > 0.0f)) return LV_END;
        const float p = ps / (ps + pn);
        if (lv_rnd(r) < p) {
            /* the volume, by its share of the scattering; T gets that volume's coefficient */
            float u = lv_rnd(r) * ps;
            int k = -1;
            for (int i = 0; i < s->n; i++) {
                if (!(sv[i] > 0.0f)) continue;
                k = i;
                if (u < sv[i]) break;
                u -= sv[i];
            }
            if (k < 0) return LV_END;
            const float a = lv_walk_value(&s->v[k].rho, &w.rho[k], t), q = p * (sv[k] / ps) * M;
            for (int j = 0; j < 3; j++) T[j] *= a * L[k].ss[j] / q;
            *t_out = t;
            *vol = k;
            return LV_SCATTER;
        }
        for (int j = 0; j < 3; j++) T[j] *= n[j] / ((1.0f - p) * M);
        if (!lv_roulette(T, r)) return LV_END;
    }
    return LV_PASS;
}

/* A point that glows, seen from o: u[0] chooses the cell, u[1..3] where in it. wi and *dist lead
 * to it; e and *pdf: radiance and density as of a lamp in direction wi. 0: nothing glows there. */
LV_FN int lv_flame_sample(const LvScene *s, const LvLanes *L, const float nm[3], const float o[3], const float u[4],
                          float wi[3], float *dist, float e[3], float *pdf) {
    if (!s->nflame) return 0;
    uint32_t a = 0u, b = s->nflame - 1u;
    while (a < b) {
        const uint32_t m = (a + b) / 2u;
        if (s->flame[m].cdf <= u[0]) a = m + 1u; else b = m;
    }
    const LvFlame *c = &s->flame[a];
    const LvVolume *v = &s->v[c->src >> 1];
    const LvLanes *l = &L[c->src >> 1];
    const int soot = (int)(c->src & 1u);
    const LvField *f = soot ? &v->soot : &v->rho;
    float x[3], p[3];
    int i[3];
    for (int j = 0; j < 3; j++) {
        x[j] = (float)c->lo[j] + 8.0f / (float)f->cells * u[1 + j];
        i[j] = (c->lo[j] & 7) * f->cells / 8;
        if (!(x[j] >= f->g.box_lo[j] && x[j] <= f->g.box_hi[j])) return 0;
    }
    float d2 = 0.0f;
    for (int j = 0; j < 3; j++) {
        p[j] = f->i2w[4 * j] * x[0] + f->i2w[4 * j + 1] * x[1] + f->i2w[4 * j + 2] * x[2] + f->i2w[4 * j + 3];
        wi[j] = p[j] - o[j];
        d2 += wi[j] * wi[j];
    }
    if (!(d2 > 0.0f)) return 0;
    *dist = sqrtf(d2);
    for (int j = 0; j < 3; j++) wi[j] /= *dist;
    tvdb_bricks_cell w;
    tvdb_bricks_find(&f->g, c->lo, &w);
    const float value = tvdb_bricks_eval(&f->g, &w, x);
    float k;
    if (soot) {
        float B[3];
        const float kelvin = v->temp_is_soot ? value : lv_present(&v->temp) ? lv_field_at(&v->temp, p) : 0.0f, y = lv_soot(v, value);
        lv_blackbody(s, nm, v->t_off + v->t_scale * kelvin, B);
        for (int j = 0; j < 3; j++) e[j] = y * l->ks[j] * v->bb * B[j];
        k = lv_soot(v, w.bound) * lv_max3(l->ks);
    } else {
        for (int j = 0; j < 3; j++) e[j] = value * l->em[j];
        k = lv_rate(l, w.bound);
    }
    if (!(k > 0.0f) || !(e[0] + e[1] + e[2] > 0.0f)) return 0;
    for (int j = 0; j < 3; j++) e[j] /= k;
    *pdf = lv_flame_density(f, c->lo, i) * d2 / k;
    return *pdf > 0.0f;
}

/* An unbiased estimate of the transmittance from o to o + tmax d. */
LV_FN void lv_transmittance(const LvScene *s, const LvLanes *L, const float o[3], const float d[3], float tmax,
                            float T[3], LvRng *r) {
    LvState w;
    float t, t1;
    T[0] = T[1] = T[2] = 1.0f;
    if (!lv_begin(s, o, d, tmax, &w, &t, &t1)) return;
    float tau = lv_free_path(r);
    for (uint32_t it = 0u; t < t1 && it < (1u << 22); it++) {
        float end = t1;
        const float M = lv_majorant(s, L, &w, t, &end);
        if (!(end > t)) end = nextafterf(t, 3.0e38f);
        if (!(M > 0.0f)) { t = end; continue; }
        if (!(t + tau / M < end)) { tau = fmaxf(tau - M * (end - t), 0.0f); t = end; continue; }
        t += tau / M;
        tau = lv_free_path(r);
        float st[3] = {0.0f, 0.0f, 0.0f};
        for (int i = 0; i < s->n; i++) {
            const float a = lv_walk_value(&s->v[i].rho, &w.rho[i], t);
            const float b = lv_soot(&s->v[i], lv_walk_value(&s->v[i].soot, &w.soot[i], t));
            for (int j = 0; j < 3; j++) st[j] += a * L[i].st[j] + b * L[i].ks[j];
        }
        for (int j = 0; j < 3; j++) T[j] *= fmaxf(1.0f - st[j] / M, 0.0f);
        if (!lv_roulette(T, r)) { T[0] = T[1] = T[2] = 0.0f; return; }
    }
}

/* The same by marching: the optical depth in steps of at most dt, for the ray-traced mode and as
 * a reference independent of the tracking. */
LV_FN void lv_march_transmittance(const LvScene *s, const LvLanes *L, const float o[3], const float d[3], float tmax,
                                  float dt, float T[3]) {
    LvState w;
    float t, t1, tau[3] = {0.0f, 0.0f, 0.0f};
    T[0] = T[1] = T[2] = 1.0f;
    if (!lv_begin(s, o, d, tmax, &w, &t, &t1)) return;
    while (t < t1) {
        float end = t1;
        const float M = lv_majorant(s, L, &w, t, &end);
        if (!(end > t)) end = nextafterf(t, 3.0e38f);
        if (M > 0.0f) {
            const int n = 1 + (int)((end - t) / dt);
            const float h = (end - t) / (float)n;
            for (int k = 0; k < n; k++) {
                const float x = t + h * ((float)k + 0.5f);
                for (int i = 0; i < s->n; i++) {
                    const float a = lv_walk_value(&s->v[i].rho, &w.rho[i], x);
                    const float b = lv_soot(&s->v[i], lv_walk_value(&s->v[i].soot, &w.soot[i], x));
                    for (int j = 0; j < 3; j++) tau[j] += h * (a * L[i].st[j] + b * L[i].ks[j]);
                }
            }
        }
        t = end;
    }
    for (int j = 0; j < 3; j++) T[j] = expf(-tau[j]);
}

#endif
