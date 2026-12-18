/* Spectral texture loader: coefficients of the 24 ColorChecker patch EXRs equal the per-spectrum
 * encoder, the projector matches it on nonuniform bands, filtering is exact on the series.
 * usage: test_lte_spectral_image <tests/data/spectral dir> */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exr.h"
#include "spectral/lte_spectral_image.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
  printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "tests/data/spectral";
  static const char *names[24] = {"1.DS", "2.LS", "3.BS", "4.FA", "5.BF", "6.BG", "7.OR", "8.PB",
    "9.MR", "10.PP", "11.YG", "12.OY", "13.BL", "14.GR", "15.RD", "16.YL", "17.MG", "18.CY",
    "19.WH", "20.N8", "21.N6", "22.N5", "23.N3", "24.BK"};
  double worst = 0.0;
  for (int p = 0; p < 24; p++) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.exr", dir, names[p]);
    lte_spectral_texture t;
    memset(&t, 0, sizeof t);
    int rc = lte_spectral_texture_load(path, &t);
    CHECK(rc == 0 && t.width == 1 && t.height == 1, "load %s rc=%d", path, rc);
    if (rc) continue;
    exr_spectral_image img;
    memset(&img, 0, sizeof img);
    CHECK(exr_spectral_load_from_file(path, NULL, &img) == EXR_SUCCESS, "reload");
    static float pairs[401][2];
    for (int i = 0; i < img.num_wavelengths && i < 401; i++) {
      pairs[i][0] = img.wavelengths[i]; pairs[i][1] = img.stokes[0][i];
    }
    float ref[8];
    lte_spectrum8_from_sampled((const float (*)[2])pairs, img.num_wavelengths, LTE_INTERP_LINEAR, ref);
    for (int k = 0; k < 8; k++) {
      double e = fabs(t.coeffs[k] - ref[k]);
      if (e > worst) worst = e;
      CHECK(e < 2e-5, "%s c%d %g vs %g", names[p], k, t.coeffs[k], ref[k]);
    }
    exr_spectral_image_free(&img);
    lte_spectral_texture_free(&t);
  }
  printf("patch coefficients vs per-spectrum encoder: worst difference %.2g\n", worst);

  /* projector on nonuniform bands, including bands that stop short of 380-780 */
  const float wl[7] = {400, 430, 500, 520, 610, 690, 740};
  float proj[8 * 7];
  lte_spectrum8_projector(wl, 7, proj);
  float vals[7] = {0.1f, 0.5f, 0.9f, 0.2f, 0.7f, 0.3f, 0.6f}, c[8], pr[7][2];
  for (int j = 0; j < 7; j++) { pr[j][0] = wl[j]; pr[j][1] = vals[j]; }
  lte_spectrum8_from_sampled((const float (*)[2])pr, 7, LTE_INTERP_LINEAR, c);
  for (int k = 0; k < 8; k++) {
    float s = 0;
    for (int j = 0; j < 7; j++) s += proj[k * 7 + j] * vals[j];
    CHECK(fabsf(s - c[k]) < 2e-5f, "projector c%d %g vs %g", k, s, c[k]);
  }

  /* 2 x 2 texture from a cube: texel (x, y) holds band j value = (j + 1) * (1 + x + 2 y) / 20 */
  float cube[3 * 4], w3[3] = {450, 550, 650};
  for (int j = 0; j < 3; j++) for (int t = 0; t < 4; t++) cube[j * 4 + t] = (float)(j + 1) * (float)(1 + t) / 20.0f;
  lte_spectral_texture t2;
  CHECK(lte_spectral_texture_from_cube(w3, 3, cube, 2, 2, &t2) == 0, "cube");
  float mid[8], tl[8], tr[8], bl[8], br[8];
  lte_spectral_texture_sample(&t2, 0.25f, 0.25f, tl);
  lte_spectral_texture_sample(&t2, 0.75f, 0.25f, tr);
  lte_spectral_texture_sample(&t2, 0.25f, 0.75f, bl);
  lte_spectral_texture_sample(&t2, 0.75f, 0.75f, br);
  lte_spectral_texture_sample(&t2, 0.5f, 0.5f, mid);
  for (int k = 0; k < 8; k++) {
    float want = 0.25f * (tl[k] + tr[k] + bl[k] + br[k]);
    CHECK(fabsf(mid[k] - want) < 1e-6f, "bilinear centre c%d", k);
    CHECK(fabsf(tl[k] - t2.coeffs[k]) < 1e-6f, "texel centre c%d", k);
  }
  float edge[8];
  lte_spectral_texture_sample(&t2, -3.0f, 5.0f, edge);
  for (int k = 0; k < 8; k++) CHECK(fabsf(edge[k] - t2.coeffs[2 * 8 + k]) < 1e-6f, "clamp c%d", k);
  lte_spectral_texture_free(&t2);
  printf("lte_spectral_image: %s\n", fails ? "FAILED" : "ok");
  return fails != 0;
}
