/* Spectral textures for LTE SpectralAPI: a spectral OpenEXR (T.<wavelength>nm channels or the
 * Fourier layout that tinyexr decodes) resampled to eight cosine coefficients per texel.
 * Needs tinyexr (src/external/tinyexr). Spec: doc/lte_spectral_api.md. */
#ifndef LTE_SPECTRAL_IMAGE_H
#define LTE_SPECTRAL_IMAGE_H

#include <stddef.h>

#include "lte_spectral.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lte_spectral_texture {
  int width, height;
  float *coeffs; /* width * height * 8, row-major from the top row of the file */
} lte_spectral_texture;

/* Linear map from n band values (ascending wavelengths wl[0..n-1], linear interpolation between
 * them, end values held outside) to the least-squares eight coefficients: out[k * n + j].
 * Equal to lte_spectrum8_from_sampled with LTE_INTERP_LINEAR, applied to every texel at once. */
void lte_spectrum8_projector(const float *wl, int n, float *out);

/* Encode a band cube laid out [band][y * width + x] (the layout of exr_spectral_image). */
int lte_spectral_texture_from_cube(const float *wl, int n, const float *cube, int width,
                                   int height, lte_spectral_texture *out);

/* Load a reflective or emissive spectral EXR. Returns 0, or a negative tinyexr result / -1. */
int lte_spectral_texture_load(const char *path, lte_spectral_texture *out);
/* Same from an in-memory EXR file. */
int lte_spectral_texture_load_memory(const void *data, size_t size, lte_spectral_texture *out);
void lte_spectral_texture_free(lte_spectral_texture *t);

/* Bilinear filtering of the coefficients (exact for the linear series); u, v in [0,1], v = 0 at
 * the top row; clamped at the edges. */
void lte_spectral_texture_sample(const lte_spectral_texture *t, float u, float v, float out[8]);

#ifdef __cplusplus
}
#endif
#endif
