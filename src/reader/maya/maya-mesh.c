/* SPDX-License-Identifier: Apache-2.0 */
/* mayaio: polygon mesh decoding.
 *
 * ASCII meshes store vertices (".vt"), edges (".ed": v0 v1 smooth), faces
 * as edge loops (".fc" polyFaces: "f N e0 e1 ..." with ~e for a reversed
 * edge, "h N ..." holes, "mu SET N uv..." per-face UV indices), UV sets
 * (".uvst[k].uvsn/.uvsp"), vertex tweaks (".pt") and creases (".cd"/".cvd"
 * dataPolyComponent).
 *
 * Binary meshes hold the same data in one "MESH" chunk (outMesh "o" or
 * cachedInMesh "ci"), big-endian:
 *   u32 nfloat, float xyz[nfloat]
 *   u32 nint, (u32 v0 | hard<<31, u32 v1)[nint/2]          edges
 *   u32 nint, u32 entry[nint]                               face edges:
 *        edge index in bits 0..28, bit 31 reversed, bits 29|30 end of loop
 *   u32 0, u32 nsets, u32 0, per set: name\0, u32 nfloat, float uv[],
 *        u32 nint, u32 uv index per face-vertex (out of range = none)
 *   u32 0, u32 has_creases, [u32, u32, u32 n, u32 edge[n], u32 n, float v[n]]
 * (layout established against .ma exports of the same scenes). */
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "maya.h"

/* double -> float / int without undefined out-of-range conversions */
static float f32(double v) {
  if (v != v) return 0.0f;
  if (v > FLT_MAX) return FLT_MAX;
  if (v < -FLT_MAX) return -FLT_MAX;
  return (float)v;
}
static int clamp_int(double v, int lo, int hi, int fallback) {
  if (!(v >= lo && v <= hi)) return fallback;
  return (int)v;
}

static int fail(char* err, size_t errlen, const char* msg) {
  if (err && errlen) snprintf(err, errlen, "%s", msg);
  return -1;
}

static uint32_t be32(const unsigned char* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static float befloat(const unsigned char* p) {
  uint32_t u = be32(p);
  float v;
  memcpy(&v, &u, sizeof(v));
  return v;
}

void maya_mesh_free(maya_mesh* m) {
  if (!m) return;
  free(m->points);
  free(m->face_counts);
  free(m->face_indices);
  for (size_t i = 0; i < m->uv_set_count; ++i) {
    free(m->uv_sets[i].name);
    free(m->uv_sets[i].uvs);
    free(m->uv_sets[i].indices);
  }
  free(m->uv_sets);
  free(m->crease_edges);
  free(m->crease_values);
  free(m->corner_vertices);
  free(m->corner_values);
  memset(m, 0, sizeof(*m));
}

/* growable int32 vector */
typedef struct ivec {
  int32_t* p;
  size_t n, cap;
} ivec;
static int ipush(ivec* v, int32_t x) {
  if (v->n == v->cap) {
    size_t c = v->cap ? v->cap * 2 : 64;
    int32_t* q = (int32_t*)realloc(v->p, c * sizeof(int32_t));
    if (!q) return 0;
    v->p = q;
    v->cap = c;
  }
  v->p[v->n++] = x;
  return 1;
}

static char* dupstr(const char* s, size_t n) {
  char* d = (char*)malloc(n + 1);
  if (!d) return NULL;
  memcpy(d, s, n);
  d[n] = 0;
  return d;
}

/* Apply ".pt" vertex tweaks. */
static void apply_tweaks(const maya_node* node, maya_mesh* m) {
  const maya_attr* pt = maya_node_attr(node, "pt");
  if (!pt) pt = maya_node_attr(node, "pnts");
  if (!pt || pt->kind != MAYA_ATTR_NUMBER || pt->elem != 3) return;
  size_t n = pt->num_count / 3;
  if (n > m->point_count) n = m->point_count;
  for (size_t i = 0; i < 3 * n; ++i) m->points[i] = f32((double)m->points[i] + pt->num[i]);
}

static void subdiv_hints(const maya_node* node, maya_mesh* m) {
  m->smooth_preview = clamp_int(maya_attr_number(node, "dsm", 0), 0, 2, 0) != 0;
  m->smooth_level = clamp_int(maya_attr_number(node, "lev", 2), 0, 16, 2);
}

/* ---- binary ------------------------------------------------------------- */

typedef struct rd {
  const unsigned char* p;
  size_t n, o;
  int bad;
} rd;
static uint32_t rd32(rd* r) {
  if (r->bad || r->n - r->o < 4) {
    r->bad = 1;
    return 0;
  }
  uint32_t v = be32(r->p + r->o);
  r->o += 4;
  return v;
}
/* a count of 4-byte items that must fit in the rest of the buffer */
static size_t rdcount(rd* r) {
  uint32_t c = rd32(r);
  if (r->bad || (size_t)c > (r->n - r->o) / 4) {
    r->bad = 1;
    return 0;
  }
  return c;
}

static int decode_binary(const maya_attr* a, maya_mesh* m, char* err, size_t errlen) {
  rd r = {a->raw, a->raw_size, 0, 0};
  size_t nf = rdcount(&r);
  if (r.bad || nf % 3) return fail(err, errlen, "Maya: malformed MESH vertices");
  m->point_count = nf / 3;
  m->points = (float*)malloc((nf ? nf : 1) * sizeof(float));
  if (!m->points) return fail(err, errlen, "Maya: out of memory");
  for (size_t i = 0; i < nf; ++i) m->points[i] = befloat(r.p + r.o + 4 * i);
  r.o += 4 * nf;
  size_t ne = rdcount(&r);
  if (r.bad || ne % 2) return fail(err, errlen, "Maya: malformed MESH edges");
  const unsigned char* edges = r.p + r.o;
  ne /= 2;
  r.o += 8 * ne;
  for (size_t i = 0; i < ne; ++i) {
    uint32_t v0 = be32(edges + 8 * i) & 0x7fffffffu, v1 = be32(edges + 8 * i + 4) & 0x7fffffffu;
    if (v0 >= m->point_count || v1 >= m->point_count) return fail(err, errlen, "Maya: MESH edge vertex out of range");
  }
  size_t nfe = rdcount(&r);
  if (r.bad) return fail(err, errlen, "Maya: malformed MESH faces");
  const unsigned char* fe = r.p + r.o;
  r.o += 4 * nfe;
  ivec counts = {0}, idx = {0};
  int32_t start = 0;
  for (size_t i = 0; i < nfe; ++i) {
    uint32_t v = be32(fe + 4 * i), e = v & 0x1fffffffu;
    if (e >= ne) {
      free(counts.p);
      free(idx.p);
      return fail(err, errlen, "Maya: MESH face edge out of range");
    }
    uint32_t v0 = be32(edges + 8 * e) & 0x7fffffffu, v1 = be32(edges + 8 * e + 4) & 0x7fffffffu;
    if (!ipush(&idx, (int32_t)((v >> 31) ? v1 : v0))) goto oom;
    if ((v & 0x60000000u) || i + 1 == nfe) {
      if (!ipush(&counts, (int32_t)(idx.n - (size_t)start))) goto oom;
      start = (int32_t)idx.n;
    }
  }
  m->face_counts = counts.p;
  m->face_count = counts.n;
  m->face_indices = idx.p;
  m->face_vertex_count = idx.n;
  /* UV sets */
  (void)rd32(&r);
  uint32_t nsets = rd32(&r);
  (void)rd32(&r);
  if (r.bad) return 0; /* older layouts: geometry only */
  if (nsets > 64) return 0;
  m->uv_sets = (maya_uv_set*)calloc(nsets ? nsets : 1, sizeof(maya_uv_set));
  if (!m->uv_sets) return fail(err, errlen, "Maya: out of memory");
  for (uint32_t s = 0; s < nsets; ++s) {
    const unsigned char* z = r.o < r.n ? (const unsigned char*)memchr(r.p + r.o, 0, r.n - r.o) : NULL;
    if (!z) break;
    size_t nl = (size_t)(z - (r.p + r.o));
    maya_uv_set* u = &m->uv_sets[m->uv_set_count];
    u->name = dupstr((const char*)r.p + r.o, nl);
    if (!u->name) return fail(err, errlen, "Maya: out of memory");
    m->uv_set_count++;
    r.o += nl + 1;
    size_t nuv = rdcount(&r);
    if (r.bad) break;
    u->uv_count = nuv / 2;
    u->uvs = (float*)malloc((nuv ? nuv : 1) * sizeof(float));
    if (!u->uvs) return fail(err, errlen, "Maya: out of memory");
    for (size_t i = 0; i < nuv; ++i) u->uvs[i] = befloat(r.p + r.o + 4 * i);
    r.o += 4 * nuv;
    size_t ni = rdcount(&r);
    if (r.bad) break;
    if (ni == m->face_vertex_count) {
      u->indices = (int32_t*)malloc((ni ? ni : 1) * sizeof(int32_t));
      if (!u->indices) return fail(err, errlen, "Maya: out of memory");
      for (size_t i = 0; i < ni; ++i) {
        uint32_t x = be32(r.p + r.o + 4 * i);
        u->indices[i] = x < u->uv_count ? (int32_t)x : -1;
      }
    }
    r.o += 4 * ni;
  }
  /* edge creases */
  (void)rd32(&r);
  uint32_t has = rd32(&r);
  if (!r.bad && has == 1) {
    (void)rd32(&r);
    (void)rd32(&r);
    size_t n = rdcount(&r);
    const unsigned char* ids = r.p + r.o;
    r.o += 4 * n;
    size_t n2 = rdcount(&r);
    if (!r.bad && n2 == n && n) {
      const unsigned char* vals = r.p + r.o;
      m->crease_edges = (int32_t*)malloc(2 * n * sizeof(int32_t));
      m->crease_values = (float*)malloc(n * sizeof(float));
      if (!m->crease_edges || !m->crease_values) return fail(err, errlen, "Maya: out of memory");
      for (size_t i = 0; i < n; ++i) {
        uint32_t e = be32(ids + 4 * i);
        float v = befloat(vals + 4 * i);
        if (e >= ne || !(v > 0)) continue;
        m->crease_edges[2 * m->crease_count] = (int32_t)(be32(edges + 8 * e) & 0x7fffffffu);
        m->crease_edges[2 * m->crease_count + 1] = (int32_t)(be32(edges + 8 * e + 4) & 0x7fffffffu);
        m->crease_values[m->crease_count++] = v;
      }
    }
  }
  return 0;
oom:
  free(counts.p);
  free(idx.p);
  return fail(err, errlen, "Maya: out of memory");
}

/* ---- ASCII -------------------------------------------------------------- */

static int next_word(const char** s, const char* end, const char** w, size_t* wl) {
  const char* p = *s;
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  if (p >= end) return 0;
  const char* b = p;
  while (p < end && !(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  *w = b;
  *wl = (size_t)(p - b);
  *s = p;
  return 1;
}
static int word_int(const char* w, size_t wl, long* v) {
  char buf[32];
  if (!wl || wl >= sizeof(buf)) return 0;
  memcpy(buf, w, wl);
  buf[wl] = 0;
  char* e;
  *v = strtol(buf, &e, 10);
  return *e == 0;
}

static int parse_creases(const maya_attr* a, int32_t** pairs, float** vals, size_t* count,
                         const double* ed, size_t ne, int vertex) {
  if (!a || a->kind != MAYA_ATTR_STRING || !a->str) return 1;
  const char *s = a->str, *end = a->str + a->str_len, *w;
  size_t wl;
  /* "Index_Data Edge N  i v  i v ..." */
  if (!next_word(&s, end, &w, &wl) || !next_word(&s, end, &w, &wl)) return 1;
  long n;
  if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &n) || n <= 0) return 1;
  if ((size_t)n > a->str_len) return 1;
  *pairs = (int32_t*)malloc((size_t)n * (vertex ? 1 : 2) * sizeof(int32_t));
  *vals = (float*)malloc((size_t)n * sizeof(float));
  if (!*pairs || !*vals) return 0;
  for (long i = 0; i < n; ++i) {
    long id;
    if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &id)) break;
    if (!next_word(&s, end, &w, &wl)) break;
    char buf[64];
    size_t l = wl < 63 ? wl : 63;
    memcpy(buf, w, l);
    buf[l] = 0;
    float v = f32(strtod(buf, NULL));
    if (id < 0 || id > 0x7fffffffL || !(v > 0)) continue;
    if (vertex) {
      (*pairs)[*count] = (int32_t)id;
    } else {
      if ((size_t)id >= ne) continue;
      (*pairs)[2 * *count] = (int32_t)ed[3 * id];
      (*pairs)[2 * *count + 1] = (int32_t)ed[3 * id + 1];
    }
    (*vals)[(*count)++] = v;
  }
  return 1;
}

static int decode_ascii(const maya_node* node, maya_mesh* m, char* err, size_t errlen, int* holes) {
  const maya_attr* vt = maya_node_attr(node, "vt");
  const maya_attr* ed = maya_node_attr(node, "ed");
  const maya_attr* fc = maya_node_attr(node, "fc");
  if (!vt || vt->kind != MAYA_ATTR_NUMBER || !fc || fc->kind != MAYA_ATTR_STRING || !ed ||
      ed->kind != MAYA_ATTR_NUMBER)
    return fail(err, errlen, "no geometry");
  m->point_count = vt->num_count / 3;
  m->points = (float*)malloc((vt->num_count ? vt->num_count : 1) * sizeof(float));
  if (!m->points) return fail(err, errlen, "Maya: out of memory");
  for (size_t i = 0; i < 3 * m->point_count; ++i) m->points[i] = f32(vt->num[i]);
  const size_t ne = ed->num_count / 3;
  for (size_t i = 0; i < ne; ++i) {
    double v0 = ed->num[3 * i], v1 = ed->num[3 * i + 1];
    if (!(v0 >= 0 && v0 < (double)m->point_count && v1 >= 0 && v1 < (double)m->point_count))
      return fail(err, errlen, "Maya: mesh edge vertex out of range");
  }
  /* UV sets present: uvst[k].uvsp */
  size_t nsets = 0;
  for (size_t k = 0; k < 64; ++k) {
    char nm[48];
    snprintf(nm, sizeof(nm), "uvst[%zu].uvsp", k);
    if (maya_node_attr(node, nm)) nsets = k + 1;
  }
  ivec counts = {0}, idx = {0};
  ivec* uvi = nsets ? (ivec*)calloc(nsets, sizeof(ivec)) : NULL;
  if (nsets && !uvi) return fail(err, errlen, "Maya: out of memory");
  const char *s = fc->str, *end = fc->str + fc->str_len, *w;
  size_t wl;
  int in_face = 0, rc = 0;
  size_t face_start = 0;
  while (next_word(&s, end, &w, &wl)) {
    if (wl == 1 && (w[0] == 'f' || w[0] == 'h')) {
      const int is_hole = w[0] == 'h';
      long n;
      if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &n) || n < 0) break;
      if (is_hole) {
        ++*holes;
        for (long i = 0; i < n; ++i)
          if (!next_word(&s, end, &w, &wl)) break;
        in_face = 0;
        continue;
      }
      face_start = idx.n;
      for (long i = 0; i < n; ++i) {
        long e;
        if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &e)) {
          rc = fail(err, errlen, "Maya: malformed polyFaces");
          goto done;
        }
        if (e > 0x7fffffffL || e < -0x7fffffffL - 1) {
          rc = fail(err, errlen, "Maya: polyFaces edge out of range");
          goto done;
        }
        long ei = e >= 0 ? e : -(e + 1);
        if ((size_t)ei >= ne) {
          rc = fail(err, errlen, "Maya: polyFaces edge out of range");
          goto done;
        }
        int32_t v = (int32_t)(e >= 0 ? ed->num[3 * ei] : ed->num[3 * ei + 1]);
        if (!ipush(&idx, v)) goto oom;
      }
      if (!ipush(&counts, (int32_t)n)) goto oom;
      for (size_t k = 0; k < nsets; ++k)
        while (uvi[k].n < face_start + (size_t)n)
          if (!ipush(&uvi[k], -1)) goto oom;
      in_face = 1;
    } else if (wl == 2 && w[0] == 'm' && w[1] == 'u') {
      long set, n;
      if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &set)) break;
      if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &n) || n < 0) break;
      for (long i = 0; i < n; ++i) {
        long u;
        if (!next_word(&s, end, &w, &wl) || !word_int(w, wl, &u)) break;
        if (in_face && set >= 0 && (size_t)set < nsets && face_start + (size_t)i < idx.n)
          uvi[set].p[face_start + (size_t)i] = (u >= 0 && u <= 0x7fffffffL) ? (int32_t)u : -1;
      }
    } else {
      /* mc/fc/...: skipped up to the next letter token */
    }
  }
  m->face_counts = counts.p;
  m->face_count = counts.n;
  m->face_indices = idx.p;
  m->face_vertex_count = idx.n;
  counts.p = idx.p = NULL;
  if (nsets) {
    m->uv_sets = (maya_uv_set*)calloc(nsets, sizeof(maya_uv_set));
    if (!m->uv_sets) goto oom;
    for (size_t k = 0; k < nsets; ++k) {
      char nm[48];
      snprintf(nm, sizeof(nm), "uvst[%zu].uvsp", k);
      const maya_attr* sp = maya_node_attr(node, nm);
      snprintf(nm, sizeof(nm), "uvst[%zu].uvsn", k);
      const char* sn = maya_attr_string(node, nm);
      maya_uv_set* u = &m->uv_sets[m->uv_set_count++];
      u->name = dupstr(sn ? sn : "", sn ? strlen(sn) : 0);
      if (!u->name) goto oom;
      if (sp && sp->kind == MAYA_ATTR_NUMBER) {
        u->uv_count = sp->num_count / 2;
        u->uvs = (float*)malloc((sp->num_count ? sp->num_count : 1) * sizeof(float));
        if (!u->uvs) goto oom;
        for (size_t i = 0; i < 2 * u->uv_count; ++i) u->uvs[i] = f32(sp->num[i]);
      }
      int any = 0;
      for (size_t i = 0; i < uvi[k].n; ++i) {
        if (uvi[k].p[i] >= (int32_t)u->uv_count) uvi[k].p[i] = -1;
        any |= uvi[k].p[i] >= 0;
      }
      if (any && uvi[k].n == m->face_vertex_count) {
        u->indices = uvi[k].p;
        uvi[k].p = NULL;
      }
    }
  }
  if (!parse_creases(maya_node_attr(node, "cd"), &m->crease_edges, &m->crease_values, &m->crease_count,
                     ed->num, ne, 0) ||
      !parse_creases(maya_node_attr(node, "cvd"), &m->corner_vertices, &m->corner_values, &m->corner_count,
                     NULL, 0, 1))
    goto oom;
done:
  free(counts.p);
  free(idx.p);
  for (size_t k = 0; k < nsets; ++k) free(uvi[k].p);
  free(uvi);
  return rc;
oom:
  rc = fail(err, errlen, "Maya: out of memory");
  goto done;
}

int maya_mesh_decode(const maya_scene* scene, const maya_node* node, maya_mesh* out, char* err, size_t errlen) {
  (void)scene;
  memset(out, 0, sizeof(*out));
  if (err && errlen) err[0] = 0;
  const maya_attr* blob = NULL;
  for (size_t i = 0; i < node->attr_count; ++i)
    if (node->attrs[i].kind == MAYA_ATTR_RAW && strcmp(node->attrs[i].type, "MESH") == 0) {
      blob = &node->attrs[i];
      break;
    }
  int holes = 0, rc;
  if (blob)
    rc = decode_binary(blob, out, err, errlen);
  else
    rc = decode_ascii(node, out, err, errlen, &holes);
  if (rc != 0) {
    maya_mesh_free(out);
    return rc;
  }
  out->holes_dropped = holes;
  apply_tweaks(node, out);
  subdiv_hints(node, out);
  return 0;
}

/* ---- component lists ---------------------------------------------------- */

long maya_component_ranges(const maya_attr* a, char kind, int32_t** ranges) {
  *ranges = NULL;
  if (!a) return 0;
  ivec v = {0};
  if (a->kind == MAYA_ATTR_STRING && a->str) {
    const char* prefix = kind == 'f' ? "f[" : kind == 'e' ? "e[" : "vtx[";
    const size_t pl = strlen(prefix);
    const char *s = a->str, *end = a->str + a->str_len, *w;
    size_t wl;
    while (next_word(&s, end, &w, &wl)) {
      if (wl <= pl || memcmp(w, prefix, pl) != 0 || w[wl - 1] != ']') continue;
      const char* b = w + pl;
      size_t bl = wl - pl - 1;
      long x, y;
      if (bl == 1 && b[0] == '*') {
        x = 0;
        y = -1;
      } else {
        const char* colon = (const char*)memchr(b, ':', bl);
        if (colon) {
          if (!word_int(b, (size_t)(colon - b), &x) || !word_int(colon + 1, bl - (size_t)(colon - b) - 1, &y)) continue;
        } else {
          if (!word_int(b, bl, &x)) continue;
          y = x;
        }
        if (x < 0 || y < x || y > 0x7fffffffL) continue;
      }
      if (!ipush(&v, (int32_t)x) || !ipush(&v, (int32_t)y)) {
        free(v.p);
        return -1;
      }
    }
  } else if (a->kind == MAYA_ATTR_RAW) {
    const uint32_t want = kind == 'f' ? 0x434d4446u /* CMDF */ : kind == 'e' ? 0x434d4445u : 0x434d4456u;
    rd r = {a->raw, a->raw_size, 0, 0};
    uint32_t entries = rd32(&r);
    for (uint32_t e = 0; e < entries && !r.bad; ++e) {
      uint32_t tag = rd32(&r);
      uint32_t n = rd32(&r);
      if (r.bad || n > (r.n - r.o) / 8) break;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t x = be32(r.p + r.o + 8 * i), y = be32(r.p + r.o + 8 * i + 4);
        if (tag != want || x > y || y > 0x7fffffffu) continue;
        if (!ipush(&v, (int32_t)x) || !ipush(&v, (int32_t)y)) {
          free(v.p);
          return -1;
        }
      }
      r.o += 8 * (size_t)n;
    }
  }
  *ranges = v.p;
  return (long)(v.n / 2);
}
