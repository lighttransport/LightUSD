/* SPDX-License-Identifier: Apache-2.0 */
/* mayaio: scene storage, lookup, detection and transform helpers. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "maya-internal.h"

typedef struct mx_priv {
  size_t used, limit, max_nodes;
  size_t input_size;
  uint32_t* table; /* name hash -> first node index + 1 (0 = empty) */
  size_t table_cap;
} mx_priv;

#define MX_NONE 0xffffffffu
#define MX_HDR 16 /* allocation header (size), keeps 16-byte alignment */

static mx_priv* P(const maya_scene* s) { return (mx_priv*)s->priv; }

int mx_fail(mx_ctx* c, const char* fmt, ...) {
  if (!c->failed && c->err && c->errlen) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, c->errlen, fmt, ap);
    va_end(ap);
  }
  c->failed = 1;
  return 0;
}

void* mx_alloc(mx_ctx* c, size_t n) { return mx_realloc(c, NULL, n); }

void* mx_realloc(mx_ctx* c, void* p, size_t n) {
  mx_priv* pr = P(c->scene);
  size_t old = 0;
  unsigned char* base = NULL;
  if (p) {
    base = (unsigned char*)p - MX_HDR;
    memcpy(&old, base, sizeof(size_t));
  }
  if (n > (size_t)-1 - MX_HDR) {
    mx_fail(c, "Maya: allocation too large");
    return NULL;
  }
  if (n > old && pr->limit && (n - old > pr->limit || pr->used + (n - old) > pr->limit)) {
    mx_fail(c, "Maya: memory limit exceeded (%zu bytes)", pr->limit);
    return NULL;
  }
  unsigned char* nb = (unsigned char*)realloc(base, n + MX_HDR);
  if (!nb) {
    mx_fail(c, "Maya: out of memory");
    return NULL;
  }
  memcpy(nb, &n, sizeof(size_t));
  pr->used = pr->used - old + n;
  return nb + MX_HDR;
}

void mx_free(maya_scene* s, void* p) {
  if (!p) return;
  unsigned char* base = (unsigned char*)p - MX_HDR;
  size_t n;
  memcpy(&n, base, sizeof(size_t));
  if (s && s->priv) P(s)->used -= n;
  free(base);
}

char* mx_strndup(mx_ctx* c, const char* s, size_t n) {
  char* d = (char*)mx_alloc(c, n + 1);
  if (!d) return NULL;
  if (n) memcpy(d, s, n);
  d[n] = 0;
  return d;
}

void mx_warn(mx_ctx* c, const char* fmt, ...) {
  maya_scene* s = c->scene;
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int k = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (k < 0) return;
  size_t len = (size_t)k < sizeof(buf) ? (size_t)k : sizeof(buf) - 1;
  if (s->warnings_len > 64 * 1024) return; /* bounded */
  const int was = c->failed;
  char* w = (char*)mx_realloc(c, s->warnings, s->warnings_len + len + 2);
  if (!w) {
    if (!was) { /* a warning never fails the parse */
      c->failed = 0;
      if (c->err && c->errlen) c->err[0] = 0;
    }
    return;
  }
  memcpy(w + s->warnings_len, buf, len);
  w[s->warnings_len + len] = '\n';
  w[s->warnings_len + len + 1] = 0;
  s->warnings = w;
  s->warnings_len += len + 1;
}

int mx_reserve(mx_ctx* c, void** arr, size_t* cap, size_t need, size_t size) {
  if (need <= *cap) return 1;
  size_t n = *cap ? *cap : 8;
  while (n < need) {
    if (n > ((size_t)-1) / 2 / size) return mx_fail(c, "Maya: array too large");
    n *= 2;
  }
  void* p = mx_realloc(c, *arr, n * size);
  if (!p) return 0;
  *arr = p;
  *cap = n;
  return 1;
}

static uint32_t hash_name(const char* s, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) h = (h ^ (unsigned char)s[i]) * 16777619u;
  return h;
}

static int table_insert(mx_ctx* c, uint32_t idx);

static int table_grow(mx_ctx* c) {
  maya_scene* s = c->scene;
  mx_priv* pr = P(s);
  size_t cap = pr->table_cap ? pr->table_cap * 2 : 1024;
  uint32_t* t = (uint32_t*)mx_alloc(c, cap * sizeof(uint32_t));
  if (!t) return 0;
  memset(t, 0, cap * sizeof(uint32_t));
  mx_free(s, pr->table);
  pr->table = t;
  pr->table_cap = cap;
  for (size_t i = 0; i < s->node_count; ++i) s->nodes[i].next_same_name = MX_NONE;
  for (size_t i = 0; i < s->node_count; ++i)
    if (!table_insert(c, (uint32_t)i)) return 0;
  return 1;
}

/* Insert node idx (chains keep creation order). */
static int table_insert(mx_ctx* c, uint32_t idx) {
  maya_scene* s = c->scene;
  mx_priv* pr = P(s);
  const char* name = s->nodes[idx].name;
  size_t len = strlen(name);
  size_t mask = pr->table_cap - 1;
  size_t i = hash_name(name, len) & mask;
  for (;;) {
    uint32_t e = pr->table[i];
    if (!e) {
      pr->table[i] = idx + 1;
      return 1;
    }
    if (strcmp(s->nodes[e - 1].name, name) == 0) {
      uint32_t k = e - 1;
      while (s->nodes[k].next_same_name != MX_NONE) k = s->nodes[k].next_same_name;
      s->nodes[k].next_same_name = idx;
      return 1;
    }
    i = (i + 1) & mask;
  }
}

static uint32_t table_first(const maya_scene* s, const char* name, size_t len) {
  mx_priv* pr = P(s);
  if (!pr->table_cap) return MX_NONE;
  size_t mask = pr->table_cap - 1;
  size_t i = hash_name(name, len) & mask;
  for (;;) {
    uint32_t e = pr->table[i];
    if (!e) return MX_NONE;
    const char* n = s->nodes[e - 1].name;
    if (strlen(n) == len && memcmp(n, name, len) == 0) return e - 1;
    i = (i + 1) & mask;
  }
}

int32_t mx_add_node(mx_ctx* c, const char* type, size_t type_len, const char* name, size_t name_len,
                    int32_t parent) {
  maya_scene* s = c->scene;
  mx_priv* pr = P(s);
  if (pr->max_nodes && s->node_count >= pr->max_nodes) {
    mx_fail(c, "Maya: node limit exceeded (%zu)", pr->max_nodes);
    return -1;
  }
  if (s->node_count >= 0x7fffffff) {
    mx_fail(c, "Maya: too many nodes");
    return -1;
  }
  if (!mx_reserve(c, (void**)&s->nodes, &s->node_cap, s->node_count + 1, sizeof(maya_node))) return -1;
  maya_node* n = &s->nodes[s->node_count];
  memset(n, 0, sizeof(*n));
  n->parent = parent;
  n->next_same_name = MX_NONE;
  n->type = mx_strndup(c, type, type_len);
  n->name = mx_strndup(c, name, name_len);
  if (!n->type || !n->name) {
    mx_free(s, n->type);
    mx_free(s, n->name);
    return -1;
  }
  uint32_t idx = (uint32_t)s->node_count++;
  if ((s->node_count + 1) * 2 > pr->table_cap) {
    if (!table_grow(c)) return -1;
  } else if (!table_insert(c, idx)) {
    return -1;
  }
  return (int32_t)idx;
}

/* Does node idx match the '|'-separated path (suffix match; a leading '|'
 * requires the match to reach the root)? */
static int match_path(const maya_scene* s, int32_t idx, const char* path, size_t len) {
  size_t end = len;
  int32_t cur = idx;
  for (;;) {
    size_t start = end;
    while (start > 0 && path[start - 1] != '|') --start;
    if (cur < 0) return 0;
    const char* nm = s->nodes[cur].name;
    if (strlen(nm) != end - start || memcmp(nm, path + start, end - start) != 0) return 0;
    cur = s->nodes[cur].parent;
    if (start == 0) return 1;        /* relative path fully matched */
    if (start == 1) return cur < 0;  /* absolute: must be a root */
    end = start - 1;
  }
}

int32_t mx_find(const maya_scene* s, const char* name, size_t len) {
  while (len && *name == ':') ++name, --len; /* root namespace */
  if (!len) return -1;
  size_t bar = len;
  while (bar > 0 && name[bar - 1] != '|') --bar;
  const char* leaf = name + bar;
  size_t leaf_len = len - bar;
  uint32_t k = table_first(s, leaf, leaf_len);
  if (bar == 0) return k == MX_NONE ? -1 : (int32_t)k;
  for (; k != MX_NONE; k = s->nodes[k].next_same_name)
    if (match_path(s, (int32_t)k, name, len)) return (int32_t)k;
  return -1;
}

int32_t maya_find_node(const maya_scene* s, const char* name) {
  if (!s || !name) return -1;
  return mx_find(s, name, strlen(name));
}

/* Split "base[a:b]" into base length and range. Returns 1 with a range. */
static int split_range(const char* full, size_t len, size_t* base_len, unsigned long long* a,
                       unsigned long long* b) {
  *base_len = len;
  if (len < 3 || full[len - 1] != ']') return 0;
  size_t open = len - 1;
  while (open > 0 && full[open - 1] != '[') --open;
  if (open == 0) return 0;
  /* full[open-1] == '[', content in [open, len-1) */
  unsigned long long x = 0, y = 0;
  size_t i = open;
  int digits = 0;
  while (i < len - 1 && full[i] >= '0' && full[i] <= '9') {
    if (x > 100000000ull) return 0;
    x = x * 10 + (unsigned)(full[i++] - '0');
    digits = 1;
  }
  if (!digits) return 0;
  y = x;
  if (i < len - 1 && full[i] == ':') {
    ++i;
    digits = 0;
    y = 0;
    while (i < len - 1 && full[i] >= '0' && full[i] <= '9') {
      if (y > 100000000ull) return 0;
      y = y * 10 + (unsigned)(full[i++] - '0');
      digits = 1;
    }
    if (!digits) return 0;
  }
  if (i != len - 1 || y < x) return 0;
  *base_len = open - 1;
  *a = x;
  *b = y;
  return 1;
}

maya_attr* mx_attr_slot(mx_ctx* c, maya_node* n, const char* name, size_t len) {
  for (size_t i = n->attr_count; i-- > 0;) {
    const char* an = n->attrs[i].name;
    if (strlen(an) == len && memcmp(an, name, len) == 0) return &n->attrs[i];
  }
  if (!mx_reserve(c, (void**)&n->attrs, &n->attr_cap, n->attr_count + 1, sizeof(maya_attr))) return NULL;
  maya_attr* a = &n->attrs[n->attr_count];
  memset(a, 0, sizeof(*a));
  a->name = mx_strndup(c, name, len);
  if (!a->name) return NULL;
  a->elem = 1;
  n->attr_count++;
  return a;
}

static void clear_values(maya_scene* s, maya_attr* a) {
  mx_free(s, a->num);
  mx_free(s, a->str);
  mx_free(s, a->raw);
  a->num = NULL;
  a->str = NULL;
  a->raw = NULL;
  a->num_count = a->str_len = a->raw_size = 0;
}

static void set_type(maya_attr* a, const char* type) {
  if (!type) return;
  size_t n = strlen(type);
  if (n >= sizeof(a->type)) n = sizeof(a->type) - 1;
  memcpy(a->type, type, n);
  a->type[n] = 0;
}

int mx_set_numbers(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
                   const double* v, size_t count) {
  size_t base_len;
  unsigned long long ra = 0, rb = 0;
  int ranged = split_range(full, full_len, &base_len, &ra, &rb);
  maya_attr* a = mx_attr_slot(c, n, full, base_len);
  if (!a) return 0;
  if (a->kind != MAYA_ATTR_NUMBER) {
    clear_values(c->scene, a);
    a->kind = MAYA_ATTR_NUMBER;
    a->elem = 1;
  }
  set_type(a, type);
  if (!ranged) {
    mx_free(c->scene, a->num);
    a->num = NULL;
    a->num_count = 0;
    if (count) {
      a->num = (double*)mx_alloc(c, count * sizeof(double));
      if (!a->num) return 0;
      memcpy(a->num, v, count * sizeof(double));
    }
    a->num_count = count;
    a->elem = count ? count : 1;
    return 1;
  }
  unsigned long long elems = rb - ra + 1;
  size_t elem = (count && count % elems == 0) ? (size_t)(count / elems) : 1;
  if (a->num_count && a->elem != elem && count) elem = a->elem ? a->elem : 1;
  /* the values may not fill the range exactly (element size mismatch):
   * size by both the range and the values written */
  const unsigned long long start64 = ra * elem;
  unsigned long long need = (ra + elems) * elem;
  if (need < start64 + count) need = start64 + count;
  if (need > (unsigned long long)(P(c->scene)->input_size) * 4 + (1u << 20))
    return mx_fail(c, "Maya: implausible array index on '%.*s'", (int)base_len, full);
  size_t start = (size_t)start64;
  if (need > a->num_count) {
    double* p = (double*)mx_realloc(c, a->num, (size_t)need * sizeof(double));
    if (!p) return 0;
    memset(p + a->num_count, 0, ((size_t)need - a->num_count) * sizeof(double));
    a->num = p;
    a->num_count = (size_t)need;
  }
  if (count) memcpy(a->num + start, v, count * sizeof(double));
  a->elem = elem;
  return 1;
}

int mx_set_string(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
                  const char* str, size_t len, int append) {
  size_t base_len;
  unsigned long long ra, rb;
  split_range(full, full_len, &base_len, &ra, &rb);
  maya_attr* a = mx_attr_slot(c, n, full, base_len);
  if (!a) return 0;
  if (a->kind != MAYA_ATTR_STRING) {
    clear_values(c->scene, a);
    a->kind = MAYA_ATTR_STRING;
    append = 0;
  }
  set_type(a, type);
  if (!append || !a->str) {
    mx_free(c->scene, a->str);
    a->str = mx_strndup(c, str, len);
    a->str_len = a->str ? len : 0;
    return a->str != NULL;
  }
  char* p = (char*)mx_realloc(c, a->str, a->str_len + len + 2);
  if (!p) return 0;
  p[a->str_len] = ' ';
  memcpy(p + a->str_len + 1, str, len);
  a->str_len += len + 1;
  p[a->str_len] = 0;
  a->str = p;
  return 1;
}

int mx_set_raw(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
               const unsigned char* raw, size_t len) {
  maya_attr* a = mx_attr_slot(c, n, full, full_len);
  if (!a) return 0;
  clear_values(c->scene, a);
  a->kind = MAYA_ATTR_RAW;
  set_type(a, type);
  a->raw = (unsigned char*)mx_alloc(c, len ? len : 1);
  if (!a->raw) return 0;
  if (len) memcpy(a->raw, raw, len);
  a->raw_size = len;
  return 1;
}

int mx_add_connection(mx_ctx* c, const char* src, size_t src_len, const char* dst, size_t dst_len) {
  maya_scene* s = c->scene;
  if (!mx_reserve(c, (void**)&s->connections, &s->connection_cap, s->connection_count + 1,
                  sizeof(maya_connection)))
    return 0;
  maya_connection* k = &s->connections[s->connection_count];
  memset(k, 0, sizeof(*k));
  k->src = mx_strndup(c, src, src_len);
  k->dst = mx_strndup(c, dst, dst_len);
  if (!k->src || !k->dst) {
    mx_free(s, k->src);
    mx_free(s, k->dst);
    return 0;
  }
  k->src_node = k->dst_node = -1;
  s->connection_count++;
  return 1;
}

int mx_add_parent_link(mx_ctx* c, int32_t child, int32_t parent) {
  maya_scene* s = c->scene;
  if (!mx_reserve(c, (void**)&s->extra_parents, &s->extra_parent_cap, s->extra_parent_count + 1,
                  sizeof(maya_parent_link)))
    return 0;
  s->extra_parents[s->extra_parent_count].child = child;
  s->extra_parents[s->extra_parent_count].parent = parent;
  s->extra_parent_count++;
  return 1;
}

/* "a|b|node.attr.x" -> node index, attr pointer. Node names cannot hold
 * '.', so the node part ends at the first '.' after the last '|'. */
static int32_t resolve_plug(const maya_scene* s, const char* plug, const char** attr) {
  const char* bar = strrchr(plug, '|');
  const char* dot = strchr(bar ? bar : plug, '.');
  size_t len = dot ? (size_t)(dot - plug) : strlen(plug);
  *attr = dot ? dot + 1 : plug + len;
  return mx_find(s, plug, len);
}

void mx_resolve_connections(maya_scene* s) {
  for (size_t i = 0; i < s->connection_count; ++i) {
    maya_connection* k = &s->connections[i];
    k->src_node = resolve_plug(s, k->src, &k->src_attr);
    k->dst_node = resolve_plug(s, k->dst, &k->dst_attr);
  }
}

maya_scene* mx_scene_new(const maya_options* o) {
  maya_scene* s = (maya_scene*)calloc(1, sizeof(maya_scene));
  mx_priv* pr = (mx_priv*)calloc(1, sizeof(mx_priv));
  if (!s || !pr) {
    free(s);
    free(pr);
    return NULL;
  }
  s->priv = pr;
  if (o) {
    pr->limit = o->max_memory;
    pr->max_nodes = o->max_nodes;
  }
  strcpy(s->linear_unit, "cm");
  strcpy(s->angle_unit, "deg");
  strcpy(s->up_axis, "y");
  return s;
}

void maya_scene_free(maya_scene* s) {
  if (!s) return;
  for (size_t i = 0; i < s->node_count; ++i) {
    maya_node* n = &s->nodes[i];
    for (size_t k = 0; k < n->attr_count; ++k) {
      clear_values(s, &n->attrs[k]);
      mx_free(s, n->attrs[k].name);
    }
    mx_free(s, n->attrs);
    mx_free(s, n->type);
    mx_free(s, n->name);
  }
  mx_free(s, s->nodes);
  for (size_t i = 0; i < s->connection_count; ++i) {
    mx_free(s, s->connections[i].src);
    mx_free(s, s->connections[i].dst);
  }
  mx_free(s, s->connections);
  mx_free(s, s->extra_parents);
  mx_free(s, s->warnings);
  if (s->priv) mx_free(s, P(s)->table);
  free(s->priv);
  free(s);
}

size_t maya_scene_memory(const maya_scene* s) { return s && s->priv ? P(s)->used : 0; }

maya_format maya_detect(const void* data, size_t size) {
  const unsigned char* p = (const unsigned char*)data;
  if (!p) return MAYA_FORMAT_UNKNOWN;
  if (size >= 12 && (memcmp(p, "FOR4", 4) == 0 || memcmp(p, "FOR8", 4) == 0)) {
    /* type "Maya" at 8 (FOR4) or 16 (FOR8) */
    if (memcmp(p, "FOR4", 4) == 0 && memcmp(p + 8, "Maya", 4) == 0) return MAYA_FORMAT_BINARY;
    if (size >= 20 && memcmp(p, "FOR8", 4) == 0 && memcmp(p + 16, "Maya", 4) == 0) return MAYA_FORMAT_BINARY;
    return MAYA_FORMAT_UNKNOWN;
  }
  /* skip a UTF-8 BOM / whitespace */
  size_t i = 0;
  if (size >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) i = 3;
  while (i < size && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n')) ++i;
  if (size - i >= 13 && memcmp(p + i, "//Maya ASCII ", 13) == 0) return MAYA_FORMAT_ASCII;
  return MAYA_FORMAT_UNKNOWN;
}

maya_scene* maya_load_memory(const void* data, size_t size, const maya_options* options, char* err,
                             size_t errlen) {
  if (err && errlen) err[0] = 0;
  maya_format f = maya_detect(data, size);
  if (f == MAYA_FORMAT_UNKNOWN) {
    if (err && errlen) snprintf(err, errlen, "Maya: not a Maya ASCII or Maya Binary file");
    return NULL;
  }
  maya_scene* s = mx_scene_new(options);
  if (!s) {
    if (err && errlen) snprintf(err, errlen, "Maya: out of memory");
    return NULL;
  }
  P(s)->input_size = size;
  s->format = f;
  mx_ctx c;
  c.scene = s;
  c.err = err;
  c.errlen = errlen;
  c.failed = 0;
  int ok = f == MAYA_FORMAT_ASCII ? mx_parse_ascii(&c, (const char*)data, size)
                                  : mx_parse_binary(&c, (const unsigned char*)data, size);
  if (!ok || c.failed) {
    if (!c.failed) mx_fail(&c, "Maya: parse failed");
    maya_scene_free(s);
    return NULL;
  }
  mx_resolve_connections(s);
  return s;
}

const maya_attr* maya_node_attr(const maya_node* n, const char* name) {
  if (!n || !name) return NULL;
  for (size_t i = 0; i < n->attr_count; ++i)
    if (strcmp(n->attrs[i].name, name) == 0) return &n->attrs[i];
  return NULL;
}

double maya_attr_number(const maya_node* n, const char* name, double fallback) {
  const maya_attr* a = maya_node_attr(n, name);
  if (!a || a->kind != MAYA_ATTR_NUMBER || !a->num_count) return fallback;
  return a->num[0];
}

size_t maya_attr_numbers(const maya_node* n, const char* name, double* out, size_t count) {
  const maya_attr* a = maya_node_attr(n, name);
  if (!a || a->kind != MAYA_ATTR_NUMBER) return 0;
  size_t k = a->num_count < count ? a->num_count : count;
  if (k) memcpy(out, a->num, k * sizeof(double));
  return k;
}

const char* maya_attr_string(const maya_node* n, const char* name) {
  const maya_attr* a = maya_node_attr(n, name);
  return a && a->kind == MAYA_ATTR_STRING ? a->str : NULL;
}

double maya_meters_per_unit(const maya_scene* s) {
  static const struct {
    const char* n;
    double m;
  } k[] = {{"mm", 0.001},  {"millimeter", 0.001}, {"cm", 0.01},       {"centimeter", 0.01},
           {"m", 1.0},     {"meter", 1.0},        {"km", 1000.0},     {"kilometer", 1000.0},
           {"in", 0.0254}, {"inch", 0.0254},      {"ft", 0.3048},     {"foot", 0.3048},
           {"yd", 0.9144}, {"yard", 0.9144},      {"mi", 1609.344},   {"mile", 1609.344}};
  if (!s) return 0.01;
  for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
    if (strcmp(s->linear_unit, k[i].n) == 0) return k[i].m;
  return 0.01;
}

double maya_degrees_per_angle_unit(const maya_scene* s) {
  if (s && (strcmp(s->angle_unit, "rad") == 0 || strcmp(s->angle_unit, "radian") == 0))
    return 180.0 / 3.14159265358979323846;
  return 1.0;
}

size_t maya_node_path(const maya_scene* s, int32_t node, char* buf, size_t buflen) {
  /* collect the chain (bounded: parent links cannot cycle, see parsers) */
  size_t total = 0;
  int32_t chain[256];
  size_t depth = 0;
  for (int32_t k = node; k >= 0 && (size_t)k < s->node_count && depth < 256; k = s->nodes[k].parent)
    chain[depth++] = k;
  for (size_t i = depth; i-- > 0;) {
    const char* nm = s->nodes[chain[i]].name;
    size_t l = strlen(nm);
    if (buf && total + 1 < buflen) buf[total] = '|';
    for (size_t j = 0; j < l; ++j)
      if (buf && total + 2 + j < buflen) buf[total + 1 + j] = nm[j];
    total += l + 1;
  }
  if (buf && buflen) buf[total < buflen ? total : buflen - 1] = 0;
  return total;
}

/* ---- transforms (row-vector matrices) ---------------------------------- */

static void m_ident(double m[16]) {
  memset(m, 0, 16 * sizeof(double));
  m[0] = m[5] = m[10] = m[15] = 1;
}
static void m_mul(const double a[16], const double b[16], double out[16]) {
  double r[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j] +
                     a[i * 4 + 3] * b[3 * 4 + j];
  memcpy(out, r, sizeof(r));
}
static void m_trans(double m[16], double x, double y, double z) {
  m_ident(m);
  m[12] = x;
  m[13] = y;
  m[14] = z;
}
static void m_rot(double m[16], int axis, double deg) {
  double r = deg * 3.14159265358979323846 / 180.0, c = cos(r), s = sin(r);
  m_ident(m);
  int a = (axis + 1) % 3, b = (axis + 2) % 3;
  m[a * 4 + a] = c;
  m[a * 4 + b] = s;
  m[b * 4 + a] = -s;
  m[b * 4 + b] = c;
}
/* Euler rotation applied in `order` (0 xyz, 1 yzx, 2 zxy, 3 xzy, 4 yxz, 5 zyx). */
static void m_euler(double m[16], const double r[3], int order) {
  static const int ord[6][3] = {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}, {0, 2, 1}, {1, 0, 2}, {2, 1, 0}};
  if (order < 0 || order > 5) order = 0;
  m_ident(m);
  for (int i = 0; i < 3; ++i) {
    double q[16];
    m_rot(q, ord[order][i], r[ord[order][i]]);
    m_mul(m, q, m);
  }
}

void maya_transform_matrix(const maya_scene* s, const maya_node* n, double out[16]) {
  double t[3] = {0, 0, 0}, r[3] = {0, 0, 0}, sc[3] = {1, 1, 1}, sh[3] = {0, 0, 0};
  double rp[3] = {0, 0, 0}, rpt[3] = {0, 0, 0}, sp[3] = {0, 0, 0}, spt[3] = {0, 0, 0};
  double ra[3] = {0, 0, 0}, jo[3] = {0, 0, 0};
  maya_attr_numbers(n, "t", t, 3);
  maya_attr_numbers(n, "r", r, 3);
  maya_attr_numbers(n, "s", sc, 3);
  maya_attr_numbers(n, "sh", sh, 3);
  maya_attr_numbers(n, "rp", rp, 3);
  maya_attr_numbers(n, "rpt", rpt, 3);
  maya_attr_numbers(n, "sp", sp, 3);
  maya_attr_numbers(n, "spt", spt, 3);
  maya_attr_numbers(n, "ra", ra, 3);
  maya_attr_numbers(n, "jo", jo, 3);
  const double k = maya_degrees_per_angle_unit(s);
  for (int i = 0; i < 3; ++i) {
    r[i] *= k;
    ra[i] *= k;
    jo[i] *= k;
  }
  const double ro_v = maya_attr_number(n, "ro", 0);
  int ro = (ro_v >= 0 && ro_v <= 5) ? (int)ro_v : 0;
  double m[16], q[16];
  m_trans(m, -sp[0], -sp[1], -sp[2]);
  m_ident(q);
  q[0] = sc[0];
  q[5] = sc[1];
  q[10] = sc[2];
  m_mul(m, q, m);
  m_ident(q); /* shear: xy, xz, yz */
  q[4] = sh[0];
  q[8] = sh[1];
  q[9] = sh[2];
  m_mul(m, q, m);
  m_trans(q, sp[0] + spt[0], sp[1] + spt[1], sp[2] + spt[2]);
  m_mul(m, q, m);
  m_trans(q, -rp[0], -rp[1], -rp[2]);
  m_mul(m, q, m);
  m_euler(q, ra, 0);
  m_mul(m, q, m);
  m_euler(q, r, ro);
  m_mul(m, q, m);
  if (n->type && strcmp(n->type, "joint") == 0) {
    m_euler(q, jo, 0);
    m_mul(m, q, m);
  }
  m_trans(q, rp[0] + rpt[0] + t[0], rp[1] + rpt[1] + t[1], rp[2] + rpt[2] + t[2]);
  m_mul(m, q, m);
  memcpy(out, m, sizeof(m));
}
