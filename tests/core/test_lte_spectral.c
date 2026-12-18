/* Checks src/spectral/lte_spectral.c against published CIE values, the Sellmeier index of
 * BK7, and the 24 ColorChecker patches. usage: test_lte_spectral <tests/data/spectral dir> */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spectral/lte_spectral.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
  printf(__VA_ARGS__); printf("\n"); } } while (0)
static int near(double a, double b, double tol) { return fabs(a - b) <= tol; }

int main(int argc, char **argv) {
  lte_illuminant id;
  CHECK(lte_illuminant_from_name("D65", &id) == 0 && id == LTE_ILLUMINANT_D65, "name D65");
  CHECK(lte_illuminant_from_name("f11", &id) == 0 && id == LTE_ILLUMINANT_F11, "name f11");
  CHECK(lte_illuminant_from_name("d66", &id) != 0, "bad name accepted");
  /* CIE tables: D65 380 nm 49.9755, 400 nm 82.7549; A 560 nm 100; E flat 100. */
  CHECK(near(lte_illuminant_eval(LTE_ILLUMINANT_D65, 380), 49.9755, 1e-3), "D65 380");
  CHECK(near(lte_illuminant_eval(LTE_ILLUMINANT_D65, 400), 82.7549, 1e-3), "D65 400");
  for (int i = 0; i < LTE_ILLUMINANT_COUNT; i++)
    CHECK(near(lte_illuminant_eval((lte_illuminant)i, 560), 100.0, 1e-3), "560 nm of %d", i);
  CHECK(near(lte_illuminant_eval(LTE_ILLUMINANT_E, 430), 100.0, 1e-3), "E flat");
  CHECK(lte_illuminant_eval(LTE_ILLUMINANT_D65, 379) == 0.0f, "outside range");
  /* Illuminant A is the 2856 K blackbody (CIE: T = 2848 K with c2 = 1.435e7 nm K, i.e. 2856 K
   * with the current c2). Compare to ~0.5 %. */
  for (int nm = 400; nm <= 760; nm += 40)
    CHECK(near(lte_illuminant_eval(LTE_ILLUMINANT_A, (float)nm) /
                   lte_blackbody_eval(2856.0f, (float)nm), 1.0, 5e-3), "A vs blackbody at %d", nm);
  /* Sellmeier, Schott BK7: n(587.6 nm) = 1.5168, n(486.1) = 1.5224, n(656.3) = 1.5143. */
  const float b[3] = {1.03961212f, 0.231792344f, 1.01046945f};
  const float c[3] = {0.00600069867f, 0.0200179144f, 103.560653f};
  CHECK(near(lte_sellmeier_ior(b, c, 587.6f), 1.5168, 2e-4), "BK7 d line");
  CHECK(near(lte_sellmeier_ior(b, c, 486.1f), 1.5224, 2e-4), "BK7 F line");
  CHECK(near(lte_sellmeier_ior(b, c, 656.3f), 1.5143, 2e-4), "BK7 C line");
  const float z[3] = {0, 0, 0};
  CHECK(lte_sellmeier_ior(z, z, 550) == 1.0f, "zero coefficients give n = 1");
  /* Sampled interpolation. */
  const float p[3][2] = {{400, 0}, {500, 1}, {600, 0}};
  CHECK(near(lte_sampled_eval(p, 3, LTE_INTERP_LINEAR, 450), 0.5, 1e-6), "linear");
  CHECK(near(lte_sampled_eval(p, 3, LTE_INTERP_HELD, 450), 0.0, 1e-6), "held");
  CHECK(near(lte_sampled_eval(p, 3, LTE_INTERP_CUBIC, 500), 1.0, 1e-6), "cubic hits samples");
  CHECK(lte_sampled_eval(p, 3, LTE_INTERP_LINEAR, 300) == 0.0f, "clamp low");
  /* Catmull-Rom reproduces linear data on nonuniform samples */
  const float lin[5][2] = {{400, 1.0f}, {430, 1.3f}, {500, 2.0f}, {520, 2.2f}, {700, 4.0f}};
  for (float nm = 405; nm < 695; nm += 17)
    CHECK(near(lte_sampled_eval(lin, 5, LTE_INTERP_CUBIC, nm), 1.0 + 0.01 * (nm - 400), 1e-4), "cubic linear at %g", nm);
  /* Flat 1 encodes to (1, 0, ...) and decodes to 1. */
  const float flat[2][2] = {{380, 1}, {780, 1}};
  float c8[8];
  lte_spectrum8_from_sampled(flat, 2, LTE_INTERP_LINEAR, c8);
  CHECK(near(c8[0], 1.0, 1e-5), "flat c0 %g", c8[0]);
  for (int k = 1; k < 8; k++) CHECK(near(c8[k], 0.0, 1e-5), "flat c%d %g", k, c8[k]);
  CHECK(near(lte_spectrum8_eval(c8, 555, 0, 1), 1.0, 1e-5), "flat decode");
  CHECK(lte_spectrum8_eval(c8, 790, 0, 1) == 0.0f, "decode outside");

  /* ColorChecker patches: mean absolute reflectance error of the 8-term encode. */
  const char *dir = argc > 1 ? argv[1] : "tests/data/spectral";
  char path[1024];
  snprintf(path, sizeof path, "%s/EstimatedReflectanceColorcheckerClassic2018_20201027.csv", dir);
  FILE *f = fopen(path, "r");
  if (!f) { printf("cannot open %s\n", path); return 2; }
  static char line[8192];
  if (!fgets(line, sizeof line, f)) return 2;
  static float v[401][2][24]; /* [band][0 = wavelength, 1 = value][patch] */
  static float pairs[24][401][2];
  int row = 0;
  while (row < 401 && fgets(line, sizeof line, f)) {
    char *s = line;
    double wl = strtod(s, &s);
    if (*s == ',') s++;
    strtod(s, &s); if (*s == ',') s++; /* 0.SD */
    for (int pch = 0; pch < 24; pch++) {
      double x = strtod(s, &s); if (*s == ',') s++;
      pairs[pch][row][0] = (float)wl; pairs[pch][row][1] = (float)x;
    }
    row++;
  }
  fclose(f); (void)v;
  CHECK(row == 401, "csv rows %d", row);
  double sum = 0, worst = 0;
  for (int pch = 0; pch < 24; pch++) {
    float cc[8];
    lte_spectrum8_from_sampled((const float (*)[2])pairs[pch], 401, LTE_INTERP_LINEAR, cc);
    double e = 0;
    for (int i = 0; i < 401; i++)
      e += fabs(lte_spectrum8_eval(cc, pairs[pch][i][0], 0, 1) - pairs[pch][i][1]);
    e /= 401; sum += e; if (e > worst) worst = e;
  }
  printf("spectrum8 on 24 patches: mean abs err %.4f, worst patch %.4f\n", sum / 24, worst);
  CHECK(sum / 24 < 0.0135 && worst < 0.04, "encode error too large");
  printf("lte_spectral: %s\n", fails ? "FAILED" : "ok");
  return fails ? 1 : 0;
}
