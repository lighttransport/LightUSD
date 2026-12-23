/*
 * spectral_color.h - colour metrics for spectra: CIE illuminants (A .. F11, blackbody), the
 * illuminant-weighted XYZ of a reflectance, CIELAB and CIEDE2000. Host only (needs the tables).
 * Used by the adaptive spectrum encoder (spectrum_fit.c) to judge a fit by colour error.
 */
#ifndef MTLXRENDER_SPECTRAL_COLOR_H_
#define MTLXRENDER_SPECTRAL_COLOR_H_

#include <math.h>
#include "spectral.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum { SC_A, SC_D50, SC_D65, SC_E, SC_F1, SC_F2, SC_F7, SC_F11, SC_NILL, SC_BB = SC_NILL };

static const float sc_ill_table[SC_NILL][81] = {
#include "spectral_illuminants.inc"
};
static const char *const sc_ill_name[SC_NILL + 1] = {"A", "D50", "D65", "E", "F1", "F2", "F7", "F11", "blackbody"};

/* Planck shape scaled to 100 at 560 nm, like the CIE tables. */
static inline double sc_planck100(double nm, double kelvin) {
    const double c2 = 1.438776877e-2;
    double l = nm * 1e-9, l0 = 560e-9;
    return 100.0 * (pow(l0, 5) * (exp(c2 / (l0 * kelvin)) - 1.0)) / (pow(l, 5) * (exp(c2 / (l * kelvin)) - 1.0));
}
/* Relative spectral power at nm; id = SC_BB uses `kelvin`. */
static inline float sc_illum(int id, float kelvin, float nm) {
    if (id == SC_BB) return (float)sc_planck100(nm, kelvin);
    float u = (nm - SP_LAMBDA_MIN) * 0.2f;
    if (!(u >= 0.0f && u <= 80.0f)) return 0.0f;
    int j = (int)u;
    if (j > 79) j = 79;
    return sc_ill_table[id][j] + (u - (float)j) * (sc_ill_table[id][j + 1] - sc_ill_table[id][j]);
}
/* Scale that makes the illuminant white Y = 1 under sp_xyz_add (5 nm table sum). */
static inline float sc_illum_scale(int id, float kelvin) {
    float y = 0.0f;
    for (int j = 0; j <= 80; ++j) y += SP_CMF[j][1] * sc_illum(id, kelvin, SP_LAMBDA_MIN + 5.0f * (float)j);
    return SP_YBAR_INTEGRAL / (5.0f * y);
}
/* XYZ of the illuminant times a reflectance given on the 400 one-nm cells (cell centres
 * 380.5 .. 779.5); r == NULL gives the illuminant white. */
static inline void sc_xyz(int id, float kelvin, const float *r, float xyz[3]) {
    float s = sc_illum_scale(id, kelvin);
    xyz[0] = xyz[1] = xyz[2] = 0.0f;
    for (int i = 0; i < 400; ++i) {
        float nm = SP_LAMBDA_MIN + (float)i + 0.5f;
        sp_xyz_add(nm, sc_illum(id, kelvin, nm) * s * (r ? r[i] : 1.0f), xyz);
    }
    for (int k = 0; k < 3; ++k) xyz[k] /= 400.0f;
}
static inline void sc_xyz_to_lab(const float xyz[3], const float white[3], double lab[3]) {
    double f[3];
    for (int i = 0; i < 3; ++i) {
        double t = xyz[i] / white[i];
        f[i] = t > 216.0 / 24389.0 ? cbrt(t) : (24389.0 / 27.0 * t + 16.0) / 116.0;
    }
    lab[0] = 116.0 * f[1] - 16.0; lab[1] = 500.0 * (f[0] - f[1]); lab[2] = 200.0 * (f[1] - f[2]);
}
static inline double sc_de2000(const double a[3], const double b[3]) {
#define SC_DEG(r) ((r) * 180.0 / M_PI)
#define SC_RAD(d) ((d) * M_PI / 180.0)
    double c1 = hypot(a[1], a[2]), c2 = hypot(b[1], b[2]), cb = 0.5 * (c1 + c2);
    double g = 0.5 * (1.0 - sqrt(pow(cb, 7) / (pow(cb, 7) + pow(25.0, 7))));
    double a1 = (1 + g) * a[1], a2 = (1 + g) * b[1];
    double C1 = hypot(a1, a[2]), C2 = hypot(a2, b[2]);
    double h1 = (C1 == 0) ? 0 : fmod(SC_DEG(atan2(a[2], a1)) + 360.0, 360.0);
    double h2 = (C2 == 0) ? 0 : fmod(SC_DEG(atan2(b[2], a2)) + 360.0, 360.0);
    double dL = b[0] - a[0], dC = C2 - C1, dh;
    if (C1 * C2 == 0) dh = 0;
    else { dh = h2 - h1; if (dh > 180) dh -= 360; else if (dh < -180) dh += 360; }
    double dH = 2 * sqrt(C1 * C2) * sin(SC_RAD(dh) / 2);
    double Lb = 0.5 * (a[0] + b[0]), Cb = 0.5 * (C1 + C2), hb;
    if (C1 * C2 == 0) hb = h1 + h2;
    else if (fabs(h1 - h2) <= 180) hb = 0.5 * (h1 + h2);
    else hb = (h1 + h2 < 360) ? 0.5 * (h1 + h2 + 360) : 0.5 * (h1 + h2 - 360);
    double T = 1 - 0.17 * cos(SC_RAD(hb - 30)) + 0.24 * cos(SC_RAD(2 * hb)) + 0.32 * cos(SC_RAD(3 * hb + 6)) - 0.20 * cos(SC_RAD(4 * hb - 63));
    double dth = 30 * exp(-pow((hb - 275) / 25, 2));
    double Rc = 2 * sqrt(pow(Cb, 7) / (pow(Cb, 7) + pow(25.0, 7)));
    double Sl = 1 + 0.015 * pow(Lb - 50, 2) / sqrt(20 + pow(Lb - 50, 2)), Sc = 1 + 0.045 * Cb, Sh = 1 + 0.015 * Cb * T;
    double Rt = -sin(SC_RAD(2 * dth)) * Rc;
    return sqrt(pow(dL / Sl, 2) + pow(dC / Sc, 2) + pow(dH / Sh, 2) + Rt * (dC / Sc) * (dH / Sh));
#undef SC_DEG
#undef SC_RAD
}
/* CIEDE2000 between two reflectances (400 cells) under one illuminant. */
static inline double sc_de_refl(int id, float kelvin, const float *r0, const float *r1) {
    float w[3], x0[3], x1[3];
    double l0[3], l1[3];
    sc_xyz(id, kelvin, NULL, w);
    sc_xyz(id, kelvin, r0, x0);
    sc_xyz(id, kelvin, r1, x1);
    sc_xyz_to_lab(x0, w, l0);
    sc_xyz_to_lab(x1, w, l1);
    return sc_de2000(l0, l1);
}

#endif /* MTLXRENDER_SPECTRAL_COLOR_H_ */
