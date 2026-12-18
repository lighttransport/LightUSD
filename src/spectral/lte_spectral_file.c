#include "lte_spectral_file.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_COLS 4096
#define MAX_ROWS 1000000

typedef struct {   /* collected table: rows of wavelengths, column-major values, NaN = missing */
  double *wl;
  double **val;    /* [ncol][nrow] */
  char (*names)[LTE_SPECTRUM_NAME_MAX];
  int ncol, nrow;
  int unit_um;
  char interp[16], quantity[48], source[160], license[48];
  double scale;
} Table;

static void seterr(char *err, size_t n, const char *fmt, ...) {
  va_list ap;
  if (!err || !n) return;
  va_start(ap, fmt);
  vsnprintf(err, n, fmt, ap);
  va_end(ap);
}

static void table_free(Table *t) {
  if (t->val) {
    for (int c = 0; c < t->ncol; ++c) free(t->val[c]);
    free(t->val);
  }
  free(t->wl);
  free(t->names);
  memset(t, 0, sizeof *t);
}

static void copy_str(char *dst, size_t n, const char *s, size_t len) {
  if (len >= n) len = n - 1;
  memcpy(dst, s, len);
  dst[len] = 0;
}

static int parse_unit(const char *s, size_t len) {   /* 1 = um, 0 = nm, -1 = unknown */
  char b[24]; size_t i;
  for (i = 0; i < len && i < sizeof b - 1; ++i) b[i] = (char)tolower((unsigned char)s[i]);
  b[i] = 0;
  if (!strcmp(b, "nanometers") || !strcmp(b, "nanometres") || !strcmp(b, "nm")) return 0;
  if (!strcmp(b, "micrometers") || !strcmp(b, "micrometres") || !strcmp(b, "um") || !strcmp(b, "\xc2\xb5m")) return 1;
  return -1;
}

static int is_number(const char *s, size_t len, double *v) {
  char buf[64], *end;
  while (len && isspace((unsigned char)*s)) { ++s; --len; }
  while (len && isspace((unsigned char)s[len - 1])) --len;
  if (!len || len >= sizeof buf) return 0;
  memcpy(buf, s, len); buf[len] = 0;
  *v = strtod(buf, &end);
  return *end == 0 && end != buf;
}

/* ---------------------------------------------------------------- CSV */

static int csv_meta(Table *t, const char *s, size_t len) {   /* "# key: value" */
  size_t k = 0;
  while (len && (*s == ' ' || *s == '\t')) { ++s; --len; }
  while (k < len && (islower((unsigned char)s[k]) || s[k] == '_')) ++k;
  if (k == 0 || k >= len || s[k] != ':') return 0;
  const char *v = s + k + 1; size_t vl = len - k - 1;
  while (vl && (*v == ' ' || *v == '\t')) { ++v; --vl; }
  while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r')) --vl;
  if (k == 4 && !strncmp(s, "unit", 4)) { int u = parse_unit(v, vl); if (u >= 0) t->unit_um = u; }
  else if (k == 8 && !strncmp(s, "quantity", 8)) copy_str(t->quantity, sizeof t->quantity, v, vl);
  else if (k == 13 && !strncmp(s, "interpolation", 13)) copy_str(t->interp, sizeof t->interp, v, vl);
  else if (k == 6 && !strncmp(s, "source", 6)) copy_str(t->source, sizeof t->source, v, vl);
  else if (k == 7 && !strncmp(s, "license", 7)) copy_str(t->license, sizeof t->license, v, vl);
  else if (k == 5 && !strncmp(s, "scale", 5)) { double d; if (is_number(v, vl, &d)) t->scale = d; }
  return 1;
}

static int split_cells(const char *line, size_t len, char delim, const char **cs, size_t *cl, int max) {
  int n = 0; size_t i = 0;
  if (delim == ' ') {
    while (i < len && n < max) {
      while (i < len && (line[i] == ' ' || line[i] == '\t')) ++i;
      if (i >= len) break;
      cs[n] = line + i;
      while (i < len && line[i] != ' ' && line[i] != '\t') ++i;
      cl[n] = (size_t)(line + i - cs[n]); ++n;
    }
    return n;
  }
  size_t st = 0;
  for (i = 0; i <= len && n < max; ++i) {
    if (i == len || line[i] == delim) { cs[n] = line + st; cl[n++] = i - st; st = i + 1; }
  }
  return n;
}

static int parse_csv(const char *p, size_t size, Table *t, char *err, size_t en) {
  const char *end = p + size;
  char delim = 0;
  int have_header = 0, ncol_decl = 0, lineno = 0;
  const char **cs = malloc(sizeof(char *) * (MAX_COLS + 1)); size_t *cl = malloc(sizeof(size_t) * (MAX_COLS + 1));
  size_t cap = 0; int rc = -1;
  t->scale = 1.0;
  if (!cs || !cl) goto done;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p)); const char *le = nl ? nl : end;
    const char *line = p; size_t len = (size_t)(le - line);
    p = nl ? nl + 1 : end; ++lineno;
    while (len && (line[len - 1] == '\r' || isspace((unsigned char)line[len - 1]))) --len;
    while (len && isspace((unsigned char)*line)) { ++line; --len; }
    if (!len) continue;
    if (line[0] == '#') { csv_meta(t, line + 1, len - 1); continue; }
    if (!delim) delim = memchr(line, ',', len) ? ',' : memchr(line, ';', len) ? ';' : memchr(line, '\t', len) ? '\t' : ' ';
    int n = split_cells(line, len, delim, cs, cl, MAX_COLS + 1);
    if (n > MAX_COLS) { seterr(err, en, "line %ld: too many columns", (long)lineno); goto done; }
    double d;
    int numeric_first = n > 0 && is_number(cs[0], cl[0], &d);
    if (!ncol_decl) {        /* first non-comment line: header or first data row */
      ncol_decl = n - 1;
      if (ncol_decl < 1) { seterr(err, en, "line %ld: need a wavelength column and at least one value column", (long)lineno); goto done; }
      t->ncol = ncol_decl;
      t->names = calloc((size_t)t->ncol, LTE_SPECTRUM_NAME_MAX);
      t->val = calloc((size_t)t->ncol, sizeof(double *));
      if (!t->names || !t->val) goto done;
      for (int c = 0; c < t->ncol; ++c) snprintf(t->names[c], LTE_SPECTRUM_NAME_MAX, "col%d", c);
      if (!numeric_first) {   /* header */
        have_header = 1;
        for (int c = 0; c < t->ncol; ++c) {
          size_t l = cl[c + 1];
          while (l && isspace((unsigned char)cs[c + 1][l - 1])) --l;
          const char *s = cs[c + 1]; while (l && isspace((unsigned char)*s)) { ++s; --l; }
          if (l) copy_str(t->names[c], LTE_SPECTRUM_NAME_MAX, s, l);
        }
        { /* "wavelength(nm)" / "lambda [um]" in the first header cell states the unit */
          char b[64]; size_t l = cl[0] < 63 ? cl[0] : 63; memcpy(b, cs[0], l); b[l] = 0;
          for (size_t i = 0; i < l; ++i) b[i] = (char)tolower((unsigned char)b[i]);
          if (strstr(b, "(nm)") || strstr(b, "[nm]")) t->unit_um = 0;
          else if (strstr(b, "(um)") || strstr(b, "[um]") || strstr(b, "(\xc2\xb5m)") || strstr(b, "[\xc2\xb5m]")) t->unit_um = 1;
        }
        continue;
      }
    }
    if (!numeric_first) { seterr(err, en, "line %ld: wavelength is not a number", (long)lineno); goto done; }
    if (t->nrow >= MAX_ROWS) { seterr(err, en, "too many rows"); goto done; }
    if ((size_t)t->nrow >= cap) {
      size_t nc = cap ? cap * 2 : 256;
      double *w = realloc(t->wl, nc * sizeof(double)); if (!w) goto done; t->wl = w;
      for (int c = 0; c < t->ncol; ++c) { double *v = realloc(t->val[c], nc * sizeof(double)); if (!v) goto done; t->val[c] = v; }
      cap = nc;
    }
    if (!isfinite(d)) { seterr(err, en, "line %ld: non-finite wavelength", (long)lineno); goto done; }
    if (t->nrow && d < t->wl[t->nrow - 1]) { seterr(err, en, "line %ld: wavelengths must not decrease", (long)lineno); goto done; }
    t->wl[t->nrow] = d;
    for (int c = 0; c < t->ncol; ++c) {
      double v = NAN;
      if (c + 1 < n && cl[c + 1] > 0) {
        if (!is_number(cs[c + 1], cl[c + 1], &v)) {
          int blank = 1; for (size_t i = 0; i < cl[c + 1]; ++i) if (!isspace((unsigned char)cs[c + 1][i])) blank = 0;
          if (!blank) { seterr(err, en, "line %ld: value is not a number", (long)lineno); goto done; }
          v = NAN;
        } else if (!isfinite(v)) { seterr(err, en, "line %ld: non-finite value", (long)lineno); goto done; }
      }
      t->val[c][t->nrow] = v;
    }
    ++t->nrow;
  }
  (void)have_header;
  if (!t->ncol || t->nrow < 2) { seterr(err, en, "fewer than two samples"); goto done; }
  rc = 0;
done:
  free(cs); free(cl);
  return rc;
}

/* ---------------------------------------------------------------- JSON (small DOM) */

typedef struct J { int type; double num; char *str; struct J **kid; char **key; int n; } J;   /* 0 null 1 bool 2 num 3 str 4 arr 5 obj */

typedef struct { const char *p, *e; int depth; } Jp;

static void j_free(J *j) {
  if (!j) return;
  for (int i = 0; i < j->n; ++i) { j_free(j->kid[i]); if (j->key) free(j->key[i]); }
  free(j->kid); free(j->key); free(j->str); free(j);
}
static void j_ws(Jp *s) { while (s->p < s->e && isspace((unsigned char)*s->p)) ++s->p; }

static char *j_string(Jp *s) {
  if (s->p >= s->e || *s->p != '"') return NULL;
  ++s->p;
  size_t cap = 32, n = 0; char *o = malloc(cap);
  if (!o) return NULL;
  while (s->p < s->e && *s->p != '"') {
    unsigned c = (unsigned char)*s->p++;
    if (c == '\\') {
      if (s->p >= s->e) { free(o); return NULL; }
      c = (unsigned char)*s->p++;
      switch (c) {
        case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break;
        case 'b': c = '\b'; break; case 'f': c = '\f'; break; case '/': case '\\': case '"': break;
        case 'u': {   /* BMP code point to UTF-8 (surrogates not combined) */
          if (s->e - s->p < 4) { free(o); return NULL; }
          unsigned u = 0; for (int i = 0; i < 4; ++i) { int h = s->p[i]; u = u * 16 + (unsigned)(isdigit(h) ? h - '0' : (tolower(h) - 'a' + 10)); }
          s->p += 4;
          if (n + 4 >= cap) { cap *= 2; o = realloc(o, cap); if (!o) return NULL; }
          if (u < 0x80) o[n++] = (char)u;
          else if (u < 0x800) { o[n++] = (char)(0xC0 | (u >> 6)); o[n++] = (char)(0x80 | (u & 63)); }
          else { o[n++] = (char)(0xE0 | (u >> 12)); o[n++] = (char)(0x80 | ((u >> 6) & 63)); o[n++] = (char)(0x80 | (u & 63)); }
          continue;
        }
        default: free(o); return NULL;
      }
    }
    if (n + 2 >= cap) { cap *= 2; o = realloc(o, cap); if (!o) return NULL; }
    o[n++] = (char)c;
  }
  if (s->p >= s->e) { free(o); return NULL; }
  ++s->p; o[n] = 0;
  return o;
}

static J *j_new(int type) { J *j = calloc(1, sizeof(J)); if (j) j->type = type; return j; }
static int j_push(J *a, J *k, char *key) {
  J **nk = realloc(a->kid, sizeof(J *) * (size_t)(a->n + 1)); if (!nk) return -1; a->kid = nk;
  if (a->type == 5) { char **kk = realloc(a->key, sizeof(char *) * (size_t)(a->n + 1)); if (!kk) return -1; a->key = kk; a->key[a->n] = key; }
  a->kid[a->n++] = k;
  return 0;
}

static J *j_value(Jp *s) {
  j_ws(s);
  if (s->p >= s->e || ++s->depth > 16) return NULL;
  J *r = NULL;
  char c = *s->p;
  if (c == '{' || c == '[') {
    r = j_new(c == '{' ? 5 : 4); if (!r) return NULL;
    char close = c == '{' ? '}' : ']'; ++s->p; j_ws(s);
    if (s->p < s->e && *s->p == close) { ++s->p; --s->depth; return r; }
    for (;;) {
      char *key = NULL; j_ws(s);
      if (c == '{') { key = j_string(s); if (!key) goto bad; j_ws(s); if (s->p >= s->e || *s->p++ != ':') { free(key); goto bad; } }
      J *v = j_value(s);
      if (!v) { free(key); goto bad; }
      if (j_push(r, v, key)) { free(key); j_free(v); goto bad; }
      j_ws(s);
      if (s->p < s->e && *s->p == ',') { ++s->p; continue; }
      if (s->p < s->e && *s->p == close) { ++s->p; break; }
      goto bad;
    }
  } else if (c == '"') {
    r = j_new(3); if (!r) return NULL; r->str = j_string(s); if (!r->str) goto bad;
  } else if (!strncmp(s->p, "null", 4) && s->e - s->p >= 4) { r = j_new(0); s->p += 4; }
  else if (!strncmp(s->p, "true", 4) && s->e - s->p >= 4) { r = j_new(1); if (r) r->num = 1; s->p += 4; }
  else if (!strncmp(s->p, "false", 5) && s->e - s->p >= 5) { r = j_new(1); s->p += 5; }
  else {
    char buf[64]; size_t l = 0;
    while (s->p + l < s->e && l < 63 && (isdigit((unsigned char)s->p[l]) || strchr("+-.eE", s->p[l]))) { buf[l] = s->p[l]; ++l; }
    if (!l) return NULL;
    buf[l] = 0; char *ep; double d = strtod(buf, &ep);
    if (*ep) return NULL;
    r = j_new(2); if (!r) return NULL; r->num = d; s->p += l;
  }
  --s->depth;
  return r;
bad:
  j_free(r);
  return NULL;
}

static J *j_get(const J *o, const char *key) {
  if (!o || o->type != 5) return NULL;
  for (int i = 0; i < o->n; ++i) if (!strcmp(o->key[i], key)) return o->kid[i];
  return NULL;
}
static void j_str(const J *o, const char *key, char *dst, size_t n) {
  J *v = j_get(o, key);
  if (v && v->type == 3) copy_str(dst, n, v->str, strlen(v->str));
}

static int cmp_dbl_idx(const void *a, const void *b) {
  double x = ((const double *)a)[0], y = ((const double *)b)[0];
  return x < y ? -1 : x > y;
}

/* number array -> double[] (NaN for null); returns count or -1 */
static int j_numbers(const J *a, double **out) {
  if (!a || a->type != 4 || a->n < 1) return -1;
  double *v = malloc(sizeof(double) * (size_t)a->n); if (!v) return -1;
  for (int i = 0; i < a->n; ++i) {
    const J *e = a->kid[i];
    if (e->type == 2 && isfinite(e->num)) v[i] = e->num;
    else if (e->type == 0) v[i] = NAN;
    else { free(v); return -1; }
  }
  *out = v;
  return a->n;
}

static int add_col(Table *t, const char *name, const double *vals) {
  double **nv = realloc(t->val, sizeof(double *) * (size_t)(t->ncol + 1)); if (!nv) return -1; t->val = nv;
  char (*nn)[LTE_SPECTRUM_NAME_MAX] = realloc(t->names, LTE_SPECTRUM_NAME_MAX * (size_t)(t->ncol + 1)); if (!nn) return -1; t->names = nn;
  double *c = malloc(sizeof(double) * (size_t)t->nrow); if (!c) return -1;
  memcpy(c, vals, sizeof(double) * (size_t)t->nrow);
  t->val[t->ncol] = c;
  copy_str(t->names[t->ncol], LTE_SPECTRUM_NAME_MAX, name, strlen(name));
  ++t->ncol;
  return 0;
}

static int parse_json(const char *data, size_t size, Table *t, char *err, size_t en) {
  Jp s = {data, data + size, 0}; J *root = NULL; double *wl = NULL, *v = NULL; int rc = -1;
  t->scale = 1.0;
  j_ws(&s); root = j_value(&s);
  if (!root || root->type != 5) { seterr(err, en, "not a JSON object"); goto done; }
  j_str(root, "quantity", t->quantity, sizeof t->quantity);
  j_str(root, "interpolation", t->interp, sizeof t->interp);
  j_str(root, "source", t->source, sizeof t->source);
  j_str(root, "license", t->license, sizeof t->license);
  { J *hdr = j_get(root, "header"); if (hdr) { if (!t->license[0]) j_str(hdr, "license", t->license, sizeof t->license); if (!t->source[0]) j_str(hdr, "description", t->source, sizeof t->source); } }
  { char u[24] = ""; j_str(root, "unit", u, sizeof u); int k = parse_unit(u, strlen(u)); if (k >= 0) t->unit_um = k; }
  { J *sc = j_get(root, "scale"); if (sc && sc->type == 2 && isfinite(sc->num)) t->scale = sc->num; }
  J *pd = j_get(root, "spectral_data");   /* PhysLight camera layout */
  if (pd) {
    J *idx = j_get(j_get(pd, "index"), "main"), *dat = j_get(j_get(pd, "data"), "main");
    if (!dat || dat->type != 5 || dat->n < 2 || !idx || idx->type != 4) { seterr(err, en, "spectral_data.data.main / index.main missing"); goto done; }
    double *pairs = malloc(sizeof(double) * 2 * (size_t)dat->n); if (!pairs) goto done;
    for (int i = 0; i < dat->n; ++i) { pairs[2 * i] = strtod(dat->key[i], NULL); pairs[2 * i + 1] = i; }
    qsort(pairs, (size_t)dat->n, 2 * sizeof(double), cmp_dbl_idx);
    t->nrow = dat->n; t->wl = malloc(sizeof(double) * (size_t)t->nrow);
    for (int i = 0; i < t->nrow; ++i) t->wl[i] = pairs[2 * i];
    for (int c = 0; c < idx->n; ++c) {
      v = malloc(sizeof(double) * (size_t)t->nrow); if (!v) { free(pairs); goto done; }
      for (int i = 0; i < t->nrow; ++i) {
        const J *row = dat->kid[(int)pairs[2 * i + 1]];
        v[i] = (row->type == 4 && c < row->n && row->kid[c]->type == 2) ? row->kid[c]->num : NAN;
      }
      int bad = add_col(t, idx->kid[c]->type == 3 ? idx->kid[c]->str : "col", v); free(v); v = NULL;
      if (bad) { free(pairs); goto done; }
    }
    free(pairs);
    rc = 0; goto done;
  }
  J *smp = j_get(root, "samples");
  if (smp && smp->type == 4) {   /* [[wl, value], ...] */
    t->nrow = smp->n; t->wl = malloc(sizeof(double) * (size_t)t->nrow); v = malloc(sizeof(double) * (size_t)t->nrow);
    if (!t->wl || !v) goto done;
    for (int i = 0; i < smp->n; ++i) {
      const J *p = smp->kid[i];
      if (p->type != 4 || p->n != 2 || p->kid[0]->type != 2 || p->kid[1]->type != 2) { seterr(err, en, "samples[%ld] is not [wavelength, value]", (long)i); goto done; }
      t->wl[i] = p->kid[0]->num; v[i] = p->kid[1]->num;
    }
    if (add_col(t, "values", v)) goto done;
    rc = 0; goto done;
  }
  int nw = j_numbers(j_get(root, "wavelengths"), &wl);
  if (nw < 2) { seterr(err, en, "need \"wavelengths\" (>= 2), or \"samples\""); goto done; }
  t->nrow = nw; t->wl = wl; wl = NULL;
  for (int i = 0; i < t->nrow; ++i) if (isnan(t->wl[i])) { seterr(err, en, "null in wavelengths"); goto done; }
  J *sp = j_get(root, "spectra"), *vals = j_get(root, "values");
  if (vals) {
    int n = j_numbers(vals, &v);
    if (n != t->nrow) { seterr(err, en, "\"values\" has a different length than \"wavelengths\""); goto done; }
    if (add_col(t, "values", v)) goto done;
  } else if (sp && (sp->type == 5 || sp->type == 4)) {
    for (int i = 0; i < sp->n; ++i) {
      const J *e = sp->kid[i]; const J *arr = e; double sc = 1.0; char nm[LTE_SPECTRUM_NAME_MAX] = "";
      if (e->type == 5) { arr = j_get(e, "values"); J *k = j_get(e, "scale"); if (k && k->type == 2) sc = k->num; j_str(e, "name", nm, sizeof nm); }
      if (sp->type == 5) copy_str(nm, sizeof nm, sp->key[i], strlen(sp->key[i]));
      if (!nm[0]) snprintf(nm, sizeof nm, "col%d", i);
      free(v); v = NULL;
      if (j_numbers(arr, &v) != t->nrow) { seterr(err, en, "spectrum \"%s\": values length differs from wavelengths", nm); goto done; }
      for (int k = 0; k < t->nrow; ++k) v[k] *= sc;
      if (add_col(t, nm, v)) goto done;
    }
  } else { seterr(err, en, "need \"values\" or \"spectra\""); goto done; }
  rc = 0;
done:
  free(wl); free(v); j_free(root);
  return rc;
}

/* ---------------------------------------------------------------- selection */

int lte_spectrum_file_parse(const char *data, size_t size, const char *select, lte_spectrum_file *out, char *err, size_t en) {
  Table t; int rc;
  memset(&t, 0, sizeof t); memset(out, 0, sizeof *out);
  if (err && en) err[0] = 0;
  if (size >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3)) { data += 3; size -= 3; }
  const char *p = data; while (p < data + size && isspace((unsigned char)*p)) ++p;
  rc = (p < data + size && *p == '{') ? parse_json(data, size, &t, err, en) : parse_csv(data, size, &t, err, en);
  if (rc) { table_free(&t); return -1; }
  int sel = 0;
  if (select && select[0]) {
    char *ep; long k = strtol(select, &ep, 10);
    if (!*ep) {
      if (k < 0 || k >= t.ncol) { seterr(err, en, "spectrum index %ld out of range", (long)k); table_free(&t); return -2; }
      sel = (int)k;
    } else {
      sel = -1;
      for (int c = 0; c < t.ncol; ++c) if (!strcmp(t.names[c], select)) { sel = c; break; }
      if (sel < 0) { seterr(err, en, "no spectrum named \"%s\"", select); table_free(&t); return -2; }
    }
  }
  int n = 0;
  out->pairs = malloc(sizeof(float[2]) * (size_t)t.nrow);
  if (!out->pairs) { table_free(&t); return -1; }
  for (int i = 0; i < t.nrow; ++i) {
    double v = t.val[sel][i];
    if (isnan(v)) continue;
    out->pairs[n][0] = (float)t.wl[i]; out->pairs[n][1] = (float)(v * t.scale); ++n;
  }
  if (n < 2) { seterr(err, en, "spectrum \"%s\" has fewer than two samples", t.names[sel]); free(out->pairs); memset(out, 0, sizeof *out); table_free(&t); return -3; }
  out->n = n; out->unit_um = t.unit_um;
  memcpy(out->interpolation, t.interp, sizeof out->interpolation); memcpy(out->quantity, t.quantity, sizeof out->quantity);
  memcpy(out->source, t.source, sizeof out->source); memcpy(out->license, t.license, sizeof out->license);
  copy_str(out->column, sizeof out->column, t.names[sel], strlen(t.names[sel]));
  out->ncolumns = t.ncol; out->names = t.names; t.names = NULL;   /* ownership moves */
  table_free(&t);
  return 0;
}

void lte_spectrum_file_free(lte_spectrum_file *f) {
  if (!f) return;
  free(f->pairs); free(f->names);
  memset(f, 0, sizeof *f);
}
