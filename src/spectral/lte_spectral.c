#include "lte_spectral.h"

#include <math.h>

static const float kIlluminants[LTE_ILLUMINANT_COUNT][81] = {
#include "lte_illuminants.inc"
};

static int lower(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int lte_illuminant_from_name(const char *name, lte_illuminant *out) {
  static const char *const names[LTE_ILLUMINANT_COUNT] = {"a", "d50", "d65", "e",
                                                          "f1", "f2",  "f7",  "f11"};
  if (!name) return -1;
  for (int i = 0; i < LTE_ILLUMINANT_COUNT; i++) {
    const char *p = name, *q = names[i];
    while (*p && *q && lower(*p) == *q) { p++; q++; }
    if (!*p && !*q) { *out = (lte_illuminant)i; return 0; }
  }
  return -1;
}

float lte_illuminant_eval(lte_illuminant id, float nm) {
  if ((unsigned)id >= LTE_ILLUMINANT_COUNT || !(nm >= LTE_LAMBDA_MIN && nm <= LTE_LAMBDA_MAX))
    return 0.0f;
  float u = (nm - LTE_LAMBDA_MIN) * 0.2f;
  int j = (int)u;
  if (j >= 80) return kIlluminants[id][80];
  float f = u - (float)j;
  return kIlluminants[id][j] + f * (kIlluminants[id][j + 1] - kIlluminants[id][j]);
}

static double planck(double nm, double t) {
  double l = nm * 1e-9;
  return 1.0 / (l * l * l * l * l * (exp(1.4388e-2 / (l * t)) - 1.0));
}

float lte_blackbody_eval(float temperature_k, float nm) {
  if (!(temperature_k > 0.0f) || !(nm >= LTE_LAMBDA_MIN && nm <= LTE_LAMBDA_MAX)) return 0.0f;
  return (float)(100.0 * planck(nm, temperature_k) / planck(560.0, temperature_k));
}

float lte_sampled_eval(const float (*p)[2], int n, lte_interp mode, float nm) {
  if (n <= 0) return 0.0f;
  if (n == 1 || nm <= p[0][0]) return p[0][1];
  if (nm >= p[n - 1][0]) return p[n - 1][1];
  int i = 0;
  while (i + 2 < n && nm >= p[i + 1][0]) i++;
  float x0 = p[i][0], x1 = p[i + 1][0], y0 = p[i][1], y1 = p[i + 1][1];
  if (mode == LTE_INTERP_HELD) return y0;
  float h = x1 - x0;
  if (!(h > 0.0f)) return y0;
  float t = (nm - x0) / h;
  if (mode == LTE_INTERP_LINEAR) return y0 + t * (y1 - y0);
  /* Catmull-Rom with tangents from the neighbouring samples; end tangents are one-sided. */
  float m0 = i > 0 ? (y1 - p[i - 1][1]) / (x1 - p[i - 1][0]) : (y1 - y0) / h;
  float m1 = i + 2 < n ? (p[i + 2][1] - y0) / (p[i + 2][0] - x0) : (y1 - y0) / h;
  m0 *= h; m1 *= h;
  float t2 = t * t, t3 = t2 * t;
  return (2 * t3 - 3 * t2 + 1) * y0 + (t3 - 2 * t2 + t) * m0 + (-2 * t3 + 3 * t2) * y1 +
         (t3 - t2) * m1;
}

float lte_sellmeier_ior(const float b[3], const float c[3], float nm) {
  double l = (double)nm * 1e-3, l2 = l * l, n2 = 1.0;
  for (int i = 0; i < 3; i++) {
    double d = l2 - (double)c[i];
    if (d != 0.0) n2 += (double)b[i] * l2 / d;
  }
  return n2 > 0.0 ? (float)sqrt(n2) : 0.0f;
}

void lte_spectrum8_from_sampled(const float (*pairs)[2], int n, lte_interp mode, float out[8]) {
  enum { K = LTE_SPECTRUM8_TERMS, N = 401 };
  double g[K][K + 1] = {{0}}; /* normal equations, augmented with the right-hand side */
  for (int i = 0; i < N; i++) {
    double th = 3.14159265358979323846 * i / (N - 1);
    double v = lte_sampled_eval(pairs, n, mode, LTE_LAMBDA_MIN + (float)i);
    double b[K];
    for (int k = 0; k < K; k++) b[k] = cos(k * th);
    for (int j = 0; j < K; j++) {
      for (int k = 0; k < K; k++) g[j][k] += b[j] * b[k];
      g[j][K] += b[j] * v;
    }
  }
  for (int i = 0; i < K; i++) { /* Gauss-Jordan with partial pivoting */
    int p = i;
    for (int r = i + 1; r < K; r++) if (fabs(g[r][i]) > fabs(g[p][i])) p = r;
    for (int c = 0; c <= K; c++) { double t = g[i][c]; g[i][c] = g[p][c]; g[p][c] = t; }
    for (int r = 0; r < K; r++) {
      if (r == i) continue;
      double f = g[r][i] / g[i][i];
      for (int c = i; c <= K; c++) g[r][c] -= f * g[i][c];
    }
  }
  for (int k = 0; k < K; k++) out[k] = (float)(g[k][K] / g[k][k]);
}

float lte_spectrum8_eval(const float c[8], float nm, float lo, float hi) {
  if (!(nm >= LTE_LAMBDA_MIN && nm <= LTE_LAMBDA_MAX)) return 0.0f;
  double th = 3.14159265358979323846 * (nm - LTE_LAMBDA_MIN) / 400.0;
  double x = cos(th), a = 1.0, b = x, s = (double)c[0] + (double)c[1] * x;
  for (int k = 2; k < LTE_SPECTRUM8_TERMS; k++) { /* Chebyshev: T_k = 2x T_{k-1} - T_{k-2} */
    double t = 2.0 * x * b - a;
    s += (double)c[k] * t;
    a = b; b = t;
  }
  return (float)(s < lo ? lo : (s > hi ? hi : s));
}
