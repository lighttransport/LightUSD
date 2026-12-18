/*
 * lte_spectral_file: read one sampled spectrum from a CSV or JSON file (LTE SpectralAPI, "Spectral input files").
 * Pure C11, no exceptions, no dependencies beyond libc. The format is defined in doc/lte_spectral_api.md.
 */
#ifndef LTE_SPECTRAL_FILE_H_
#define LTE_SPECTRAL_FILE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LTE_SPECTRUM_NAME_MAX 64

typedef struct lte_spectrum_file {
  int n;                       /* number of (wavelength, value) pairs of the selected spectrum, >= 2 */
  float (*pairs)[2];           /* wavelength (in `unit`), value (already multiplied by `scale`) */
  int unit_um;                 /* 1: wavelengths are micrometers, 0: nanometers */
  char interpolation[16];      /* "" (not stated), "linear", "held" or "cubic" */
  char quantity[48];           /* free text, e.g. "reflectance"; "" if not stated */
  char source[160];            /* provenance text; "" if not stated */
  char license[48];            /* data licence text; "" if not stated */
  char column[LTE_SPECTRUM_NAME_MAX]; /* name of the spectrum that was selected */
  int ncolumns;                /* spectra available in the file */
  char (*names)[LTE_SPECTRUM_NAME_MAX]; /* their names (header cells, JSON keys; "colN" when unnamed) */
} lte_spectrum_file;

/* Parse CSV (anything that does not start with '{' after optional BOM and whitespace) or JSON.
 * `select`: NULL or "" picks the first spectrum; a decimal integer picks that 0-based index; otherwise the name
 * (case-sensitive). Returns 0 on success; otherwise a negative value and a message in `err` (may be NULL).
 * Free with lte_spectrum_file_free. The result is zeroed on failure. */
int lte_spectrum_file_parse(const char *data, size_t size, const char *select, lte_spectrum_file *out,
                            char *err, size_t err_size);

void lte_spectrum_file_free(lte_spectrum_file *f);

#ifdef __cplusplus
}
#endif
#endif
