#include "lte_spectral_image.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"

void lte_spectrum8_projector(const float *wl, int n, float *out) {
  enum { K = LTE_SPECTRUM8_TERMS, N = 401 };
  static const double pi = 3.14159265358979323846;
  double g[K][2 * K];
  for (int j = 0; j < K; j++)
    for (int k = 0; k < 2 * K; k++) g[j][k] = 0.0;
  for (int j = 0; j < K; j++) {
    for (int k = 0; k < K; k++) {
      double s = 0.0;
      for (int i = 0; i < N; i++) s += cos(j * pi * i / (N - 1)) * cos(k * pi * i / (N - 1));
      g[j][k] = s;
    }
    g[j][K + j] = 1.0;
  }
  for (int i = 0; i < K; i++) { /* Gauss-Jordan: [G | I] -> [I | G^-1] */
    int p = i;
    for (int r = i + 1; r < K; r++) if (fabs(g[r][i]) > fabs(g[p][i])) p = r;
    for (int c = 0; c < 2 * K; c++) { double t = g[i][c]; g[i][c] = g[p][c]; g[p][c] = t; }
    double d = g[i][i];
    for (int c = 0; c < 2 * K; c++) g[i][c] /= d;
    for (int r = 0; r < K; r++) {
      if (r == i) continue;
      double f = g[r][i];
      for (int c = 0; c < 2 * K; c++) g[r][c] -= f * g[i][c];
    }
  }
  for (int i = 0; i < K * n; i++) out[i] = 0.0f;
  double *acc = (double *)calloc((size_t)K * (size_t)n, sizeof(double));
  if (!acc) return;
  for (int i = 0; i < N; i++) { /* grid point i: wavelength 380 + i */
    double w = LTE_LAMBDA_MIN + i, b[K], pk[K];
    for (int m = 0; m < K; m++) b[m] = cos(m * pi * i / (N - 1));
    for (int k = 0; k < K; k++) {
      pk[k] = 0.0;
      for (int m = 0; m < K; m++) pk[k] += g[k][K + m] * b[m];
    }
    int j0, j1 = -1;
    double f = 0.0;
    if (n == 1 || w <= wl[0]) j0 = 0;
    else if (w >= wl[n - 1]) j0 = n - 1;
    else {
      j0 = 0;
      while (j0 + 2 < n && w >= wl[j0 + 1]) j0++;
      j1 = j0 + 1;
      double h = (double)wl[j1] - (double)wl[j0];
      f = h > 0.0 ? (w - wl[j0]) / h : 0.0;
    }
    for (int k = 0; k < K; k++) {
      acc[(size_t)k * n + j0] += pk[k] * (j1 < 0 ? 1.0 : 1.0 - f);
      if (j1 >= 0) acc[(size_t)k * n + j1] += pk[k] * f;
    }
  }
  for (int i = 0; i < K * n; i++) out[i] = (float)acc[i];
  free(acc);
}

int lte_spectral_texture_from_cube(const float *wl, int n, const float *cube, int width,
                                   int height, lte_spectral_texture *out) {
  if (!wl || !cube || !out || n < 1 || width < 1 || height < 1) return -1;
  size_t px = (size_t)width * (size_t)height;
  float *proj = (float *)malloc((size_t)LTE_SPECTRUM8_TERMS * (size_t)n * sizeof(float));
  float *co = (float *)calloc(px * LTE_SPECTRUM8_TERMS, sizeof(float));
  if (!proj || !co) { free(proj); free(co); return -1; }
  lte_spectrum8_projector(wl, n, proj);
  for (int j = 0; j < n; j++) {
    const float *band = cube + (size_t)j * px;
    for (int k = 0; k < LTE_SPECTRUM8_TERMS; k++) {
      float p = proj[(size_t)k * n + j];
      if (p == 0.0f) continue;
      for (size_t t = 0; t < px; t++) co[t * LTE_SPECTRUM8_TERMS + k] += p * band[t];
    }
  }
  free(proj);
  out->width = width; out->height = height; out->coeffs = co;
  return 0;
}

static int texture_from_image(exr_spectral_image *img, lte_spectral_texture *out) {
  int rc = -1;
  if ((img->type == EXR_SPECTRUM_REFLECTIVE || img->type == EXR_SPECTRUM_EMISSIVE) &&
      img->num_wavelengths > 0 && img->stokes[0])
    rc = lte_spectral_texture_from_cube(img->wavelengths, img->num_wavelengths, img->stokes[0],
                                        img->width, img->height, out);
  exr_spectral_image_free(img);
  return rc;
}

int lte_spectral_texture_load(const char *path, lte_spectral_texture *out) {
  exr_spectral_image img;
  memset(&img, 0, sizeof img);
  exr_result r = exr_spectral_load_from_file(path, NULL, &img);
  if (r != EXR_SUCCESS) return r < 0 ? (int)r : -(int)r;
  return texture_from_image(&img, out);
}

int lte_spectral_texture_load_memory(const void *data, size_t size, lte_spectral_texture *out) {
  exr_spectral_image img;
  memset(&img, 0, sizeof img);
  exr_result r = exr_spectral_load_from_memory(data, size, NULL, &img);
  if (r != EXR_SUCCESS) return r < 0 ? (int)r : -(int)r;
  return texture_from_image(&img, out);
}

void lte_spectral_texture_free(lte_spectral_texture *t) {
  if (!t) return;
  free(t->coeffs);
  t->coeffs = NULL; t->width = t->height = 0;
}

void lte_spectral_texture_sample(const lte_spectral_texture *t, float u, float v, float out[8]) {
  float x = u * (float)t->width - 0.5f, y = v * (float)t->height - 0.5f;
  x = fminf(fmaxf(x, 0.0f), (float)(t->width - 1));
  y = fminf(fmaxf(y, 0.0f), (float)(t->height - 1));
  int x0 = (int)x, y0 = (int)y;
  int x1 = x0 + 1 < t->width ? x0 + 1 : x0, y1 = y0 + 1 < t->height ? y0 + 1 : y0;
  float fx = x - (float)x0, fy = y - (float)y0;
  const float *a = t->coeffs + ((size_t)y0 * t->width + x0) * 8, *b = t->coeffs + ((size_t)y0 * t->width + x1) * 8;
  const float *c = t->coeffs + ((size_t)y1 * t->width + x0) * 8, *d = t->coeffs + ((size_t)y1 * t->width + x1) * 8;
  for (int k = 0; k < 8; k++) {
    float top = a[k] + fx * (b[k] - a[k]), bot = c[k] + fx * (d[k] - c[k]);
    out[k] = top + fy * (bot - top);
  }
}
