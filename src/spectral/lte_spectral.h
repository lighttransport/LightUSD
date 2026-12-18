/* LTE SpectralAPI numerics (pure C11, no allocation, thread-safe).
 * Spec: doc/lte_spectral_api.md. Wavelengths are in nanometres unless a name says otherwise. */
#ifndef LTE_SPECTRAL_H
#define LTE_SPECTRAL_H

#ifdef __cplusplus
extern "C" {
#endif

#define LTE_SPECTRUM8_TERMS 8
#define LTE_LAMBDA_MIN 380.0f
#define LTE_LAMBDA_MAX 780.0f

typedef enum lte_illuminant {
  LTE_ILLUMINANT_A, LTE_ILLUMINANT_D50, LTE_ILLUMINANT_D65, LTE_ILLUMINANT_E,
  LTE_ILLUMINANT_F1, LTE_ILLUMINANT_F2, LTE_ILLUMINANT_F7, LTE_ILLUMINANT_F11,
  LTE_ILLUMINANT_COUNT
} lte_illuminant;

typedef enum lte_interp { LTE_INTERP_LINEAR, LTE_INTERP_HELD, LTE_INTERP_CUBIC } lte_interp;

/* Parse a preset name ("a", "d50", "d65", "e", "f1", "f2", "f7", "f11"; case-insensitive).
 * Returns 0 and fills *out, or -1. */
int lte_illuminant_from_name(const char *name, lte_illuminant *out);

/* CIE relative SPD, 100 at 560 nm; linear between the 5 nm samples, 0 outside 380-780 nm. */
float lte_illuminant_eval(lte_illuminant id, float nm);

/* Planck blackbody at temperature_k, scaled to 100 at 560 nm; 0 outside 380-780 nm. */
float lte_blackbody_eval(float temperature_k, float nm);

/* Sampled data: pairs (wavelength, value) sorted by wavelength, n >= 1. Values outside the
 * sampled range clamp to the end samples. CUBIC is Catmull-Rom on the nonuniform samples. */
float lte_sampled_eval(const float (*pairs)[2], int n, lte_interp mode, float nm);

/* Refractive index from Sellmeier coefficients (C in square micrometres), wavelength in nm:
 * sqrt(max(n^2, 0)). Not clamped; LightBSDF clamps to [1.05, 3]. */
float lte_sellmeier_ior(const float b[3], const float c[3], float nm);

/* Cosine-basis spectrum: s(l) = sum_k c[k] cos(k pi t), t = (l - 380) / 400. */
void lte_spectrum8_from_sampled(const float (*pairs)[2], int n, lte_interp mode, float out[8]);
/* Decode at nm, clamped to [lo, hi]; 0 outside 380-780 nm. */
float lte_spectrum8_eval(const float c[8], float nm, float lo, float hi);

#ifdef __cplusplus
}
#endif
#endif
