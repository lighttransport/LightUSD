/* Tests src/spectral/lte_spectral_file.c (CSV / JSON spectrum input). usage: test_lte_spectral_file <tests/data/spectral dir> */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spectral/lte_spectral_file.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); \
  printf(__VA_ARGS__); printf("\n"); } } while (0)
static int near(double a, double b, double tol) { return fabs(a - b) <= tol; }

static char *slurp(const char *dir, const char *name, size_t *n) {
  char path[1024]; snprintf(path, sizeof path, "%s/files/%s", dir, name);
  FILE *f = fopen(path, "rb"); if (!f) { printf("cannot open %s\n", path); exit(2); }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  char *b = malloc((size_t)sz + 1); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) exit(2); b[sz] = 0; fclose(f); *n = (size_t)sz; return b;
}
static int parse_str(const char *s, const char *sel, lte_spectrum_file *o, char *err) {
  return lte_spectrum_file_parse(s, strlen(s), sel, o, err, 256);
}

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "tests/data/spectral";
  char err[256]; lte_spectrum_file f; size_t n; char *b;

  b = slurp(dir, "flat_gold.csv", &n);
  CHECK(lte_spectrum_file_parse(b, n, NULL, &f, err, sizeof err) == 0, "csv: %s", err);
  CHECK(f.n == 7 && f.ncolumns == 3 && !strcmp(f.column, "gold"), "default column n=%d col=%s", f.n, f.column);
  CHECK(!strcmp(f.names[1], "silver") && !strcmp(f.names[2], "half"), "names");
  CHECK(!f.unit_um && !strcmp(f.interpolation, "linear") && !strcmp(f.quantity, "reflectance"), "csv meta");
  CHECK(!strncmp(f.source, "synthetic", 9) && !strcmp(f.license, "CC0-1.0"), "csv source/license");
  CHECK(near(f.pairs[0][0], 400, 0) && near(f.pairs[3][1], 0.70, 1e-6), "csv values");
  lte_spectrum_file_free(&f);
  CHECK(lte_spectrum_file_parse(b, n, "silver", &f, err, sizeof err) == 0 && near(f.pairs[2][1], 0.97, 1e-6), "select by name");
  lte_spectrum_file_free(&f);
  CHECK(lte_spectrum_file_parse(b, n, "2", &f, err, sizeof err) == 0 && !strcmp(f.column, "half"), "select by index");
  lte_spectrum_file_free(&f);
  CHECK(lte_spectrum_file_parse(b, n, "copper", &f, err, sizeof err) != 0 && strstr(err, "copper"), "unknown name: %s", err);
  CHECK(lte_spectrum_file_parse(b, n, "3", &f, err, sizeof err) != 0, "index out of range");
  CHECK(f.pairs == NULL && f.n == 0, "failure leaves the result empty");
  free(b);

  b = slurp(dir, "percent_um_semicolon.csv", &n);   /* semicolon, um, scale 0.01, empty cell skipped */
  CHECK(lte_spectrum_file_parse(b, n, NULL, &f, err, sizeof err) == 0, "semicolon: %s", err);
  CHECK(f.unit_um == 1 && f.n == 3 && near(f.pairs[0][1], 0.10, 1e-6) && near(f.pairs[2][0], 0.70, 1e-6) && near(f.pairs[2][1], 0.40, 1e-6),
        "um/scale/missing n=%d", f.n);
  CHECK(!strcmp(f.column, "R"), "named column");
  lte_spectrum_file_free(&f); free(b);

  b = slurp(dir, "noheader.tsv", &n);
  CHECK(lte_spectrum_file_parse(b, n, "1", &f, err, sizeof err) == 0 && f.n == 3 && near(f.pairs[1][1], 2, 0) && !strcmp(f.column, "col1"), "tsv no header");
  lte_spectrum_file_free(&f); free(b);

  CHECK(parse_str("\xEF\xBB\xBF" "400 1\n500 2\n", NULL, &f, err) == 0 && f.n == 2, "BOM + whitespace delimiter: %s", err);
  lte_spectrum_file_free(&f);
  CHECK(parse_str("wavelength (nm),v\r\n400,1\r\n500,2\r\n", NULL, &f, err) == 0 && f.n == 2 && !f.unit_um, "CRLF");
  lte_spectrum_file_free(&f);
  CHECK(parse_str("wavelength [um],v\n0.4,1\n0.5,2\n", NULL, &f, err) == 0 && f.unit_um == 1, "unit from header cell");
  lte_spectrum_file_free(&f);
  CHECK(parse_str("400,1\n500,2\n500,3\n600,4\n", NULL, &f, err) == 0 && f.n == 4, "repeated wavelength (step) allowed");
  lte_spectrum_file_free(&f);

  CHECK(parse_str("400,1\n300,2\n", NULL, &f, err) != 0 && strstr(err, "decrease"), "decreasing: %s", err);
  CHECK(parse_str("400,1\n500,abc\n", NULL, &f, err) != 0 && strstr(err, "not a number"), "bad value: %s", err);
  CHECK(parse_str("400,1\n", NULL, &f, err) != 0, "one sample");
  CHECK(parse_str("400,nan\n500,1\n", NULL, &f, err) != 0 && strstr(err, "non-finite"), "nan rejected: %s", err);
  CHECK(parse_str("400,inf\n500,1\n", NULL, &f, err) != 0 && strstr(err, "non-finite"), "inf rejected: %s", err);
  CHECK(parse_str("", NULL, &f, err) != 0, "empty");
  CHECK(parse_str("# only comments\n", NULL, &f, err) != 0, "comments only");

  b = slurp(dir, "spectra.json", &n);
  CHECK(lte_spectrum_file_parse(b, n, NULL, &f, err, sizeof err) == 0 && f.ncolumns == 3 && !strcmp(f.column, "flat") && f.n == 4, "json multi: %s", err);
  CHECK(!strcmp(f.quantity, "emission") && !strcmp(f.license, "CC0-1.0") && !strcmp(f.interpolation, "linear"), "json meta");
  lte_spectrum_file_free(&f);
  CHECK(lte_spectrum_file_parse(b, n, "ramp", &f, err, sizeof err) == 0 && near(f.pairs[3][1], 1.5, 1e-6) && near(f.pairs[2][1], 1.0, 1e-6), "json per-spectrum scale 0.01");
  lte_spectrum_file_free(&f);
  CHECK(lte_spectrum_file_parse(b, n, "gap", &f, err, sizeof err) == 0 && f.n == 3 && near(f.pairs[1][0], 600, 0), "json null = missing sample");
  lte_spectrum_file_free(&f); free(b);

  b = slurp(dir, "single.json", &n);
  CHECK(lte_spectrum_file_parse(b, n, NULL, &f, err, sizeof err) == 0 && f.n == 4 && f.unit_um == 1 && !strcmp(f.quantity, "ior") && near(f.pairs[0][1], 1.53, 1e-6), "json samples");
  lte_spectrum_file_free(&f); free(b);

  b = slurp(dir, "camera_physlight.json", &n);   /* keys are strings, unsorted: must be sorted numerically */
  CHECK(lte_spectrum_file_parse(b, n, "G", &f, err, sizeof err) == 0 && f.n == 3 && near(f.pairs[0][0], 380, 0) && near(f.pairs[1][0], 390, 0) && near(f.pairs[0][1], 0.1, 1e-6) && near(f.pairs[2][1], 0.4, 1e-6), "physlight layout: %s", err);
  CHECK(!strcmp(f.license, "CC0-1.0") && f.ncolumns == 3 && !strcmp(f.names[2], "B"), "physlight header/columns");
  lte_spectrum_file_free(&f); free(b);

  CHECK(parse_str("{ \"wavelengths\": [1,2], \"values\": [1] }", NULL, &f, err) != 0 && strstr(err, "different length"), "json length mismatch: %s", err);
  CHECK(parse_str("{ \"wavelengths\": [1,2], ", NULL, &f, err) != 0, "truncated json");
  CHECK(parse_str("{ \"wavelengths\": [400,500], \"values\": [1,\"x\"] }", NULL, &f, err) != 0, "string in values");
  { char deep[64]; memset(deep, '[', 40); deep[40] = 0; CHECK(parse_str(deep, NULL, &f, err) != 0, "deep nesting rejected"); }

  if (argc > 2) {   /* real PhysLight camera JSON (optional): 81 samples 380-780 nm, R/G/B */
    FILE *fp = fopen(argv[2], "rb");
    if (fp) { fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET); char *d = malloc((size_t)sz); if (fread(d, 1, (size_t)sz, fp) == (size_t)sz) {
        CHECK(lte_spectrum_file_parse(d, (size_t)sz, "G", &f, err, sizeof err) == 0 && f.n == 81 && near(f.pairs[0][0], 380, 0) && near(f.pairs[80][0], 780, 0), "real physlight json: %s", err);
        lte_spectrum_file_free(&f); } free(d); fclose(fp); }
  }
  if (fails) { printf("%d FAILED\n", fails); return 1; }
  printf("ok\n");
  return 0;
}
