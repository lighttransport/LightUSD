/*
 * spectrum_var.h - adaptive spectra for offline rendering (EXT-004).
 *
 * A spectrum is either the 8-term cosine series of spectral.h (smooth spectra, 2 x float4, the
 * fast path) or a knot curve with as many knots as its accuracy budget needs (peaky spectra,
 * band-cut and band-pass filters, line spectra, where a cosine series rings). Each curve segment
 * has its own mode:
 *   SPV_LINEAR   straight line between the knots
 *   SPV_HELD     step: the left knot's value up to the right knot (exact filter edges)
 *   SPV_HERMITE  cubic Hermite with Fritsch-Butland tangents, so the segment stays inside the
 *                range of its two knot values (no overshoot, a [0,1] curve stays in [0,1])
 * Outside the first and last knot the end value is held.
 */
#ifndef MTLXRENDER_SPECTRUM_VAR_H_
#define MTLXRENDER_SPECTRUM_VAR_H_

#include <stdint.h>
#include "spectral.h"

#define SPV_MAXK 64
enum { SPV_LINEAR = 0, SPV_HELD = 1, SPV_HERMITE = 2 };
enum { SPV_S8 = 0, SPV_CURVE = 1 };

typedef struct {
    int n;                      /* knots, 2 .. SPV_MAXK, lam strictly increasing */
    float lam[SPV_MAXK], val[SPV_MAXK], tan[SPV_MAXK];
    uint8_t mode[SPV_MAXK];     /* mode of the segment [i, i + 1] */
    uint8_t lut[400];           /* segment holding wavelength 380 + b (set by spv_curve_finish) */
} SpCurve;

typedef struct {
    int kind;                   /* SPV_S8 or SPV_CURVE */
    float s8[8];
    SpCurve curve;
} SpVar;

/* Fritsch-Butland tangents (zero at the ends and next to a non-Hermite segment) and the
 * wavelength -> segment table. Call after filling n, lam, val, mode. */
SP_FN void spv_curve_finish(SpCurve *c) {
    int n = c->n;
    for (int i = 0; i < n; ++i) c->tan[i] = 0.0f;
    for (int i = 1; i + 1 < n; ++i) {
        if (c->mode[i - 1] != SPV_HERMITE || c->mode[i] != SPV_HERMITE) continue;
        float h0 = c->lam[i] - c->lam[i - 1], h1 = c->lam[i + 1] - c->lam[i];
        float d0 = (c->val[i] - c->val[i - 1]) / h0, d1 = (c->val[i + 1] - c->val[i]) / h1;
        if (d0 * d1 > 0.0f)
            c->tan[i] = 3.0f * (h0 + h1) / ((2.0f * h1 + h0) / d0 + (h1 + 2.0f * h0) / d1);
    }
    int seg = 0;
    for (int b = 0; b < 400; ++b) {
        float w = SP_LAMBDA_MIN + (float)b;
        while (seg + 2 < n && c->lam[seg + 1] <= w) ++seg;
        c->lut[b] = (uint8_t)seg;
    }
}

SP_FN float spv_curve_eval(const SpCurve *c, float nm) {
    int n = c->n;
    if (nm <= c->lam[0]) return c->val[0];
    if (nm >= c->lam[n - 1]) return c->val[n - 1];
    int b = (int)(nm - SP_LAMBDA_MIN);
    int i = c->lut[b < 0 ? 0 : (b > 399 ? 399 : b)];
    while (i + 2 < n && c->lam[i + 1] <= nm) ++i;
    float x0 = c->lam[i], x1 = c->lam[i + 1], y0 = c->val[i], y1 = c->val[i + 1];
    switch (c->mode[i]) {
    case SPV_HELD: return y0;
    case SPV_HERMITE: {
        float h = x1 - x0, t = (nm - x0) / h, t2 = t * t, t3 = t2 * t;
        return (2.0f * t3 - 3.0f * t2 + 1.0f) * y0 + (t3 - 2.0f * t2 + t) * h * c->tan[i] +
               (-2.0f * t3 + 3.0f * t2) * y1 + (t3 - t2) * h * c->tan[i + 1];
    }
    default: return y0 + (y1 - y0) * ((nm - x0) / (x1 - x0));
    }
}

/* Value at nm, clamped to [lo, hi] (reflectance 0..1, emission 0..1e30). */
SP_FN float spv_eval(const SpVar *s, float nm, float lo, float hi) {
    if (s->kind == SPV_S8) return sp_s8_eval(s->s8, nm, lo, hi);
    float v = spv_curve_eval(&s->curve, nm);
    return fmaxf(lo, fminf(hi, v));
}

#endif /* MTLXRENDER_SPECTRUM_VAR_H_ */
