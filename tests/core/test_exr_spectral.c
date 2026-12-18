/* Loads the 24 ColorChecker Classic 2018 spectral patch EXRs (1x1, 401 bands, 380-780 nm)
 * and checks every band against the source CSV (float32 rounding only).
 * usage: test_exr_spectral <data-dir>   (default tests/data/spectral) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exr.h"

#define CSV "EstimatedReflectanceColorcheckerClassic2018_20201027.csv"

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "tests/data/spectral";
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", dir, CSV);
  FILE *f = fopen(path, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", path); return 2; }
  static char line[8192];
  if (!fgets(line, sizeof line, f)) return 2;
  char names[32][16]; int ncol = 0;
  for (char *t = strtok(line, ",\r\n"); t && ncol < 32; t = strtok(NULL, ",\r\n"))
    snprintf(names[ncol++], 16, "%s", t);
  static double v[401][32]; int nrow = 0;
  while (nrow < 401 && fgets(line, sizeof line, f)) {
    char *p = line;
    for (int c = 0; c < ncol; c++) { v[nrow][c] = strtod(p, &p); if (*p == ',') p++; }
    nrow++;
  }
  fclose(f);
  if (nrow != 401 || ncol != 26) { fprintf(stderr, "bad csv %d x %d\n", nrow, ncol); return 2; }

  int fails = 0; double worst = 0;
  for (int c = 2; c < ncol; c++) { /* column 0 = wavelength, 1 = 0.SD (not a patch) */
    snprintf(path, sizeof path, "%s/%s.exr", dir, names[c]);
    exr_spectral_image img; memset(&img, 0, sizeof img);
    exr_result r = exr_spectral_load_from_file(path, NULL, &img);
    if (r != EXR_SUCCESS || img.width != 1 || img.height != 1 ||
        img.type != EXR_SPECTRUM_REFLECTIVE || img.num_wavelengths != 401) {
      fprintf(stderr, "FAIL load %s (r=%d)\n", path, (int)r); fails++; continue;
    }
    for (int i = 0; i < 401; i++) {
      double e = fabs(img.stokes[0][i] - v[i][c]);
      if (img.wavelengths[i] != (float)(380 + i)) { fails++; break; }
      if (e > worst) worst = e;
      if (e > 1e-6) { fprintf(stderr, "FAIL %s band %d: %g vs %g\n", names[c], i,
                              img.stokes[0][i], v[i][c]); fails++; break; }
    }
    exr_spectral_image_free(&img);
  }
  printf("spectral colorchecker: %d patches, max abs err %.3g, %s\n", ncol - 2, worst,
         fails ? "FAILED" : "ok");
  return fails ? 1 : 0;
}
