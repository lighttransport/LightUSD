/*
 * Spectral primitives for LightBSDF spectral (EXT-004; design: doc/design/lightbsdf-spectral.md
 * in the conformance repository). Header-only, no allocation.
 *
 * A reflectance is `spectrum8`: eight coefficients of cos(k pi t), t = (nm - 380) / 400,
 * decoded and clamped to [0, 1]. Three wavelengths form a "hero set": they fill the three
 * colour channels of the RGB code in lightbsdf.h, so a non-dispersive spectral evaluation costs
 * one RGB evaluation.
 */
#ifndef MTLXRENDER_SPECTRAL_H_
#define MTLXRENDER_SPECTRAL_H_

#include <math.h>

/* Device builds define SP_FN (and LB_FN for lightbsdf.h) as static inline __host__ __device__. */
#ifndef SP_FN
#define SP_FN static inline
#endif

#define SP_LAMBDA_MIN 380.0f
#define SP_LAMBDA_MAX 780.0f
#define SP_NWL 3 /* wavelengths per hero set = colour channels of lightbsdf.h */

/* Tables (host only): SP_NO_TABLES drops them and the functions that read them, for device
 * code that needs only the BSDF path (sp_s8_*, sp_sellmeier, sp_hero). */
#ifndef SP_NO_TABLES
#include "spectral_tables.inc"
#endif

/* ---- spectrum8 ----------------------------------------------------------- */

/* cos(pi t) of the wavelength: shared by every spectrum decoded at that wavelength. */
SP_FN float sp_s8_x(float nm) {
    return cosf(3.14159265358979323846f * (nm - SP_LAMBDA_MIN) * 0.0025f);
}
/* T_k(x) = cos(k pi t), k = 0..7, by the Chebyshev recurrence. Compute once per wavelength and
 * take sp_s8_dot for every spectrum decoded there. */
SP_FN void sp_s8_basis(float x, float T[8]) {
    T[0] = 1.0f; T[1] = x;
    for (int k = 2; k < 8; ++k) T[k] = 2.0f * x * T[k - 1] - T[k - 2];
}
SP_FN float sp_s8_dot(const float c[8], const float T[8], float lo, float hi) {
    float s = c[0] + c[1] * T[1];
    for (int k = 2; k < 8; ++k) s += c[k] * T[k];
    return fmaxf(lo, fminf(hi, s));
}
/* Basis of the three lanes of a hero set at once: the three recurrences are independent, so
 * the k-outer order lets them overlap. T[i] belongs to x[i]. */
SP_FN void sp_s8_basis3(const float x[3], float T[3][8]) {
    for (int i = 0; i < 3; ++i) { T[i][0] = 1.0f; T[i][1] = x[i]; }
    for (int k = 2; k < 8; ++k)
        for (int i = 0; i < 3; ++i) T[i][k] = 2.0f * x[i] * T[i][k - 1] - T[i][k - 2];
}

/* Four spectra at one wavelength: out[j] = clamp(sum_k c[j][k] T[k], lo, hi). SSE2 where
 * available (the coefficients are two float4 each); the sum order differs from sp_s8_dot, so
 * results agree to rounding. */
#if defined(__SSE2__) && !defined(__CUDACC__) && !defined(__HIPCC__)
#include <emmintrin.h>
SP_FN void sp_s8_dot4(const float *c0, const float *c1, const float *c2, const float *c3,
                      const float T[8], float lo, float hi, float out[4]) {
    __m128 tl = _mm_loadu_ps(T), th = _mm_loadu_ps(T + 4);
    __m128 a = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(c0), tl), _mm_mul_ps(_mm_loadu_ps(c0 + 4), th));
    __m128 b = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(c1), tl), _mm_mul_ps(_mm_loadu_ps(c1 + 4), th));
    __m128 c = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(c2), tl), _mm_mul_ps(_mm_loadu_ps(c2 + 4), th));
    __m128 d = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(c3), tl), _mm_mul_ps(_mm_loadu_ps(c3 + 4), th));
    _MM_TRANSPOSE4_PS(a, b, c, d); /* rows now hold the four partial sums of one spectrum each */
    __m128 s = _mm_add_ps(_mm_add_ps(a, b), _mm_add_ps(c, d));
    s = _mm_min_ps(_mm_max_ps(s, _mm_set1_ps(lo)), _mm_set1_ps(hi));
    _mm_storeu_ps(out, s);
}
#else
SP_FN void sp_s8_dot4(const float *c0, const float *c1, const float *c2, const float *c3,
                      const float T[8], float lo, float hi, float out[4]) {
    const float *c[4] = {c0, c1, c2, c3};
    for (int j = 0; j < 4; ++j) {
        float s[4] = {0, 0, 0, 0};
        for (int k = 0; k < 8; ++k) s[k & 3] += c[j][k] * T[k];
        float v = (s[0] + s[1]) + (s[2] + s[3]);
        out[j] = fmaxf(lo, fminf(hi, v));
    }
}
#endif

/* sum c_k cos(k pi t) by the Chebyshev recurrence from x = sp_s8_x(nm), clamped to [lo, hi].
 * The caller has checked that nm is in range. */
SP_FN float sp_s8_eval_x(const float c[8], float x, float lo, float hi) {
    float a = 1.0f, b = x, s = c[0] + c[1] * x;
    for (int k = 2; k < 8; ++k) {
        float t = 2.0f * x * b - a;
        s += c[k] * t;
        a = b; b = t;
    }
    return fmaxf(lo, fminf(hi, s));
}
/* As above for one wavelength; 0 outside 380-780. */
SP_FN float sp_s8_eval(const float c[8], float nm, float lo, float hi) {
    if (!(nm >= SP_LAMBDA_MIN && nm <= SP_LAMBDA_MAX)) return 0.0f;
    return sp_s8_eval_x(c, sp_s8_x(nm), lo, hi);
}
SP_FN float sp_refl(const float c[8], float nm) { return sp_s8_eval(c, nm, 0.0f, 1.0f); }

#ifndef SP_NO_TABLES
/* Linear Rec.709 colour -> coefficients (least rough spectrum with that colour under D65;
 * white -> flat 1). Exact when the decoded series stays within [0, 1]. */
SP_FN void sp_s8_from_rgb(const float rgb[3], float c[8]) {
    for (int k = 0; k < 8; ++k)
        c[k] = SP_UPLIFT[k][0] * rgb[0] + SP_UPLIFT[k][1] * rgb[1] + SP_UPLIFT[k][2] * rgb[2];
}
/* Colour of the unclamped series under D65 (perfect reflector = (1,1,1)). */
SP_FN void sp_s8_to_rgb(const float c[8], float rgb[3]) {
    for (int i = 0; i < 3; ++i) {
        float s = 0.0f;
        for (int k = 0; k < 8; ++k) s += c[k] * SP_M_RGB[k][i];
        rgb[i] = s;
    }
}
#endif
SP_FN void sp_s8_mix(const float a[8], const float b[8], float t, float out[8]) {
    for (int k = 0; k < 8; ++k) out[k] = a[k] + t * (b[k] - a[k]);
}
SP_FN void sp_s8_flat(float v, float c[8]) {
    c[0] = v;
    for (int k = 1; k < 8; ++k) c[k] = 0.0f;
}

/* ---- refractive index ---------------------------------------------------- */

/* Sellmeier: n^2 = 1 + sum B_i l^2 / (l^2 - C_i), l in um, C in um^2. All B zero means no
 * dispersion: the caller then uses its scalar index. Not clamped (lightbsdf.h clamps). */
SP_FN int sp_sellmeier_on(const float b[3]) { return b[0] != 0.0f || b[1] != 0.0f || b[2] != 0.0f; }
SP_FN float sp_sellmeier(const float b[3], const float c[3], float nm) {
    float l = nm * 1e-3f, l2 = l * l, n2 = 1.0f;
    for (int i = 0; i < 3; ++i) {
        float d = l2 - c[i];
        if (d != 0.0f) n2 += b[i] * l2 / d;
    }
    return n2 > 0.0f ? sqrtf(n2) : 0.0f;
}

/* ---- wavelength sampling and colour -------------------------------------- */

/* Hero set: SP_NWL wavelengths evenly spaced in the interval (stride 400/3 nm), rotated by u in
 * [0,1). Each wavelength is uniform on [380, 780), so the density is 1/400 for each. */
SP_FN void sp_hero(float u, float nm[SP_NWL]) {
    for (int i = 0; i < SP_NWL; ++i) {
        float f = u + (float)i / (float)SP_NWL;
        f -= floorf(f);
        nm[i] = SP_LAMBDA_MIN + 400.0f * f;
    }
}
#ifndef SP_NO_TABLES
SP_FN void sp_cmf(float nm, float xyz[3]) {
    float u = (nm - SP_LAMBDA_MIN) * 0.2f;
    if (!(u >= 0.0f && u <= 80.0f)) { xyz[0] = xyz[1] = xyz[2] = 0.0f; return; }
    int j = (int)u;
    if (j > 79) j = 79;
    float f = u - (float)j;
    for (int i = 0; i < 3; ++i) xyz[i] = SP_CMF[j][i] + f * (SP_CMF[j + 1][i] - SP_CMF[j][i]);
}
SP_FN float sp_d65(float nm) {
    float u = (nm - SP_LAMBDA_MIN) * 0.2f;
    if (!(u >= 0.0f && u <= 80.0f)) return 0.0f;
    int j = (int)u;
    if (j > 79) j = 79;
    return SP_D65[j] + (u - (float)j) * (SP_D65[j + 1] - SP_D65[j]);
}
/* Adds the contribution of one wavelength sample of radiance L (uniform density) to xyz;
 * divide the sum by the number of samples. Radiance 1 at every wavelength gives Y = 1. */
SP_FN void sp_xyz_add(float nm, float L, float xyz[3]) {
    float c[3];
    sp_cmf(nm, c);
    float k = L * 400.0f / SP_YBAR_INTEGRAL;
    for (int i = 0; i < 3; ++i) xyz[i] += c[i] * k;
}
#endif
SP_FN void sp_xyz_to_rgb(const float xyz[3], float rgb[3]) {
    rgb[0] =  3.2404542f * xyz[0] - 1.5371385f * xyz[1] - 0.4985314f * xyz[2];
    rgb[1] = -0.9692660f * xyz[0] + 1.8760108f * xyz[1] + 0.0415560f * xyz[2];
    rgb[2] =  0.0556434f * xyz[0] - 0.2040259f * xyz[1] + 1.0572252f * xyz[2];
}

#endif /* MTLXRENDER_SPECTRAL_H_ */
