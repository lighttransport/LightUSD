/* SPDX-License-Identifier: Apache-2.0 */
/* mayaio: Maya ASCII (.ma) reader. A .ma file is a MEL script; only the
 * commands Maya writes for scene data are interpreted (createNode, setAttr,
 * connectAttr, parent, select -ne, currentUnit, requires, file). Others
 * are skipped up to their ';'. */
#include <stdlib.h>
#include <string.h>

#include "maya-internal.h"

typedef struct tok {
  const char* p;
  size_t len;
  int quoted; /* p/len exclude the quotes; escapes not yet resolved */
} tok;

typedef struct ascii_state {
  mx_ctx* c;
  const char* d;
  size_t n, pos;
  tok* toks;
  size_t tok_count, tok_cap;
  double* nums;
  size_t num_cap;
  char* sbuf; /* unescape / join scratch */
  size_t sbuf_cap;
  int32_t current; /* node for relative setAttr */
} ascii_state;

static int is_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v'; }

/* Read the next statement's tokens. Returns 0 at end of input, -1 on error. */
static int next_statement(ascii_state* st) {
  const char* d = st->d;
  size_t n = st->n, i = st->pos;
  st->tok_count = 0;
  /* skip whitespace and comments between statements */
  for (;;) {
    while (i < n && is_space(d[i])) ++i;
    if (i + 1 < n && d[i] == '/' && d[i + 1] == '/') {
      while (i < n && d[i] != '\n') ++i;
      continue;
    }
    if (i + 1 < n && d[i] == '/' && d[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(d[i] == '*' && d[i + 1] == '/')) ++i;
      i = i + 2 <= n ? i + 2 : n;
      continue;
    }
    break;
  }
  if (i >= n) {
    st->pos = n;
    return 0;
  }
  for (;;) {
    while (i < n && is_space(d[i])) ++i;
    if (i >= n) break;
    if (d[i] == ';') {
      ++i;
      break;
    }
    tok t;
    if (d[i] == '"') {
      size_t s = ++i;
      while (i < n && d[i] != '"') {
        if (d[i] == '\\' && i + 1 < n) ++i;
        ++i;
      }
      if (i >= n) return mx_fail(st->c, "Maya ASCII: unterminated string"), -1;
      t.p = d + s;
      t.len = i - s;
      t.quoted = 1;
      ++i;
    } else {
      size_t s = i;
      while (i < n && !is_space(d[i]) && d[i] != ';' && d[i] != '"') ++i;
      t.p = d + s;
      t.len = i - s;
      t.quoted = 0;
    }
    if (!mx_reserve(st->c, (void**)&st->toks, &st->tok_cap, st->tok_count + 1, sizeof(tok))) return -1;
    st->toks[st->tok_count++] = t;
  }
  st->pos = i;
  return 1;
}

static int teq(const tok* t, const char* s) {
  size_t l = strlen(s);
  return !t->quoted && t->len == l && memcmp(t->p, s, l) == 0;
}

/* Unescape a quoted token into the scratch buffer (NUL-terminated). */
static const char* unescape(ascii_state* st, const tok* t, size_t* out_len) {
  if (!mx_reserve(st->c, (void**)&st->sbuf, &st->sbuf_cap, t->len + 1, 1)) return NULL;
  size_t o = 0;
  for (size_t i = 0; i < t->len; ++i) {
    char ch = t->p[i];
    if (t->quoted && ch == '\\' && i + 1 < t->len) {
      char e = t->p[++i];
      ch = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e;
    }
    st->sbuf[o++] = ch;
  }
  st->sbuf[o] = 0;
  *out_len = o;
  return st->sbuf;
}

static int parse_number(const tok* t, double* v) {
  char buf[80];
  if (t->quoted || t->len == 0 || t->len >= sizeof(buf)) return 0;
  memcpy(buf, t->p, t->len);
  buf[t->len] = 0;
  if (strcmp(buf, "yes") == 0 || strcmp(buf, "on") == 0 || strcmp(buf, "true") == 0) return *v = 1, 1;
  if (strcmp(buf, "no") == 0 || strcmp(buf, "off") == 0 || strcmp(buf, "false") == 0) return *v = 0, 1;
  char* end = NULL;
  double x = strtod(buf, &end);
  if (!end || *end) return 0;
  *v = x;
  return 1;
}

static int32_t node_of(ascii_state* st, const tok* t) {
  size_t len;
  const char* s = unescape(st, t, &len);
  return s ? mx_find(st->c->scene, s, len) : -1;
}

static int cmd_create_node(ascii_state* st) {
  tok* tk = st->toks;
  size_t n = st->tok_count;
  const tok *type = NULL, *name = NULL, *parent = NULL;
  int shared = 0;
  for (size_t i = 1; i < n; ++i) {
    if ((teq(&tk[i], "-n") || teq(&tk[i], "-name")) && i + 1 < n)
      name = &tk[++i];
    else if ((teq(&tk[i], "-p") || teq(&tk[i], "-parent")) && i + 1 < n)
      parent = &tk[++i];
    else if (teq(&tk[i], "-s") || teq(&tk[i], "-shared"))
      shared = 1;
    else if (!tk[i].quoted && tk[i].len && tk[i].p[0] == '-')
      ; /* -ss, -skipSelect */
    else if (!type)
      type = &tk[i];
  }
  if (!type) return 1;
  int32_t p = -1;
  if (parent) {
    p = node_of(st, parent);
    if (st->c->failed) return 0;
    if (p < 0) mx_warn(st->c, "Maya ASCII: createNode parent '%.*s' not found", (int)parent->len, parent->p);
  }
  char type_buf[128];
  size_t tl = type->len < sizeof(type_buf) - 1 ? type->len : sizeof(type_buf) - 1;
  memcpy(type_buf, type->p, tl);
  size_t nl = 0;
  const char* nm = "";
  if (name) {
    nm = unescape(st, name, &nl);
    if (!nm) return 0;
  }
  int32_t idx = mx_add_node(st->c, type_buf, tl, nm, nl, p);
  if (idx < 0) return 0;
  st->c->scene->nodes[idx].shared = shared;
  st->current = idx;
  return 1;
}

/* setAttr flags taking one argument */
static int setattr_flag_arg(const tok* t) {
  static const char* k[] = {"-s", "-size", "-k", "-keyable", "-l", "-lock", "-cb", "-channelBox", "-ch",
                            "-capacityHint", "-type", "-typ"};
  for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
    if (teq(t, k[i])) return 1;
  return 0;
}

static int cmd_set_attr(ascii_state* st) {
  tok* tk = st->toks;
  size_t n = st->tok_count;
  const tok* type = NULL;
  size_t i = 1;
  const tok* attr = NULL;
  for (; i < n; ++i) {
    if (!tk[i].quoted && tk[i].len > 1 && tk[i].p[0] == '-' && !(tk[i].p[1] >= '0' && tk[i].p[1] <= '9') &&
        tk[i].p[1] != '.') {
      if (setattr_flag_arg(&tk[i]) && i + 1 < n) {
        if (teq(&tk[i], "-type") || teq(&tk[i], "-typ")) type = &tk[i + 1];
        ++i;
      }
      continue;
    }
    attr = &tk[i++];
    break;
  }
  if (!attr) return 1;
  /* trailing flags after the attribute (rare): only -type */
  size_t vbegin = i, vend = n;
  if (!type && vbegin + 1 < vend && teq(&tk[vbegin], "-type")) {
    type = &tk[vbegin + 1];
    vbegin += 2;
  }
  /* target node and attribute name */
  size_t alen;
  const char* a = unescape(st, attr, &alen);
  if (!a) return 0;
  char name[512];
  if (alen >= sizeof(name)) return 1; /* absurd attribute name: skip */
  memcpy(name, a, alen + 1);
  int32_t node = st->current;
  const char* an = name;
  if (name[0] == '.') {
    an = name + 1;
  } else {
    char* bar = strrchr(name, '|');
    char* dot = strchr(bar ? bar : name, '.');
    if (!dot) return 1;
    node = mx_find(st->c->scene, name, (size_t)(dot - name));
    an = dot + 1;
  }
  if (node < 0) return 1;
  maya_node* nd = &st->c->scene->nodes[node];
  size_t an_len = strlen(an);
  char tname[32] = {0};
  if (type) {
    size_t tl = type->len < sizeof(tname) - 1 ? type->len : sizeof(tname) - 1;
    memcpy(tname, type->p, tl);
  }
  /* string-like values */
  const int is_string = strcmp(tname, "string") == 0 || strcmp(tname, "stringArray") == 0 ||
                        strcmp(tname, "componentList") == 0;
  if (is_string) {
    size_t k = vbegin;
    if (strcmp(tname, "string") != 0 && k < vend && !tk[k].quoted) ++k; /* count */
    int first = 1;
    for (; k < vend; ++k) {
      size_t l;
      const char* s = unescape(st, &tk[k], &l);
      if (!s) return 0;
      if (!mx_set_string(st->c, nd, an, an_len, tname, s, l, !first)) return 0;
      first = 0;
    }
    if (first && !mx_set_string(st->c, nd, an, an_len, tname, "", 0, 0)) return 0;
    return 1;
  }
  /* numeric arrays with a leading count */
  size_t k = vbegin;
  if ((strcmp(tname, "doubleArray") == 0 || strcmp(tname, "Int32Array") == 0 ||
       strcmp(tname, "floatArray") == 0 || strcmp(tname, "pointArray") == 0 ||
       strcmp(tname, "vectorArray") == 0 || strcmp(tname, "Int64Array") == 0) &&
      k < vend)
    ++k;
  /* numbers (or a free-form text value: polyFaces, dataPolyComponent, ...) */
  if (vend - k > st->num_cap &&
      !mx_reserve(st->c, (void**)&st->nums, &st->num_cap, vend - k, sizeof(double)))
    return 0;
  size_t cnt = 0;
  int numeric = 1;
  for (size_t j = k; j < vend; ++j) {
    if (!parse_number(&tk[j], &st->nums[cnt])) {
      numeric = 0;
      break;
    }
    ++cnt;
  }
  if (numeric && strcmp(tname, "polyFaces") != 0 && strcmp(tname, "dataPolyComponent") != 0)
    return mx_set_numbers(st->c, nd, an, an_len, tname, st->nums, cnt);
  /* text: join the tokens with spaces (quoted ones unescaped) */
  size_t total = 0;
  for (size_t j = k; j < vend; ++j) total += tk[j].len + 1;
  char* joined = (char*)mx_alloc(st->c, total + 1);
  if (!joined) return 0;
  size_t o = 0;
  for (size_t j = k; j < vend; ++j) {
    if (o) joined[o++] = ' ';
    memcpy(joined + o, tk[j].p, tk[j].len);
    o += tk[j].len;
  }
  joined[o] = 0;
  /* polyFaces continue across setAttr ".fc[500:999]" chunks written
   * without -type: append to the existing value. */
  int append = strcmp(tname, "polyFaces") == 0;
  if (!tname[0]) {
    size_t bl = an_len;
    while (bl && an[bl - 1] != '[') --bl;
    const maya_attr* prev = NULL;
    for (size_t q = 0; bl && q < nd->attr_count; ++q)
      if (strlen(nd->attrs[q].name) == bl - 1 && memcmp(nd->attrs[q].name, an, bl - 1) == 0)
        prev = &nd->attrs[q];
    if (prev && prev->kind == MAYA_ATTR_STRING && strcmp(prev->type, "polyFaces") == 0) {
      append = 1;
      strcpy(tname, "polyFaces");
    }
  }
  int ok = mx_set_string(st->c, nd, an, an_len, tname, joined, o, append);
  mx_free(st->c->scene, joined);
  return ok;
}

static int cmd_connect_attr(ascii_state* st) {
  const tok* q[2];
  size_t nq = 0;
  for (size_t i = 1; i < st->tok_count && nq < 2; ++i)
    if (st->toks[i].quoted) q[nq++] = &st->toks[i];
  if (nq < 2) return 1;
  size_t l0, l1;
  const char* s0 = unescape(st, q[0], &l0);
  if (!s0) return 0;
  char* a = mx_strndup(st->c, s0, l0);
  if (!a) return 0;
  const char* s1 = unescape(st, q[1], &l1);
  int ok = s1 && mx_add_connection(st->c, a, l0, s1, l1);
  mx_free(st->c->scene, a);
  return ok;
}

static int is_ancestor(const maya_scene* s, int32_t anc, int32_t node) {
  size_t guard = 0;
  for (int32_t k = node; k >= 0 && guard <= s->node_count; k = s->nodes[k].parent, ++guard)
    if (k == anc) return 1;
  return 0;
}

static int cmd_parent(ascii_state* st) {
  int add = 0, world = 0;
  const tok* q[2];
  size_t nq = 0;
  for (size_t i = 1; i < st->tok_count; ++i) {
    if (teq(&st->toks[i], "-add") || teq(&st->toks[i], "-addObject"))
      add = 1;
    else if (teq(&st->toks[i], "-w") || teq(&st->toks[i], "-world"))
      world = 1;
    else if (st->toks[i].quoted && nq < 2)
      q[nq++] = &st->toks[i];
  }
  if (nq < 1) return 1;
  int32_t child = node_of(st, q[0]);
  int32_t parent = (!world && nq > 1) ? node_of(st, q[1]) : -1;
  if (st->c->failed) return 0;
  if (child < 0) return 1;
  maya_scene* s = st->c->scene;
  if (parent >= 0 && is_ancestor(s, child, parent)) {
    mx_warn(st->c, "Maya ASCII: parent cycle ignored");
    return 1;
  }
  if (add) return parent >= 0 ? mx_add_parent_link(st->c, child, parent) : 1;
  s->nodes[child].parent = parent;
  return 1;
}

static void copy_tok(char* dst, size_t cap, const tok* t) {
  size_t l = t->len < cap - 1 ? t->len : cap - 1;
  memcpy(dst, t->p, l);
  dst[l] = 0;
}

static void cmd_current_unit(ascii_state* st) {
  maya_scene* s = st->c->scene;
  for (size_t i = 1; i + 1 < st->tok_count; ++i) {
    if (teq(&st->toks[i], "-l") || teq(&st->toks[i], "-linear")) {
      char u[32];
      copy_tok(u, sizeof(u), &st->toks[++i]);
      static const char* k[][2] = {{"millimeter", "mm"}, {"centimeter", "cm"}, {"meter", "m"},
                                   {"kilometer", "km"},  {"inch", "in"},       {"foot", "ft"},
                                   {"yard", "yd"},       {"mile", "mi"}};
      for (size_t j = 0; j < sizeof(k) / sizeof(k[0]); ++j)
        if (strcmp(u, k[j][0]) == 0) strcpy(u, k[j][1]);
      copy_tok(s->linear_unit, sizeof(s->linear_unit), &(tok){u, strlen(u), 0});
    } else if (teq(&st->toks[i], "-a") || teq(&st->toks[i], "-angle")) {
      char u[32];
      copy_tok(u, sizeof(u), &st->toks[++i]);
      strcpy(s->angle_unit, (strcmp(u, "radian") == 0 || strcmp(u, "rad") == 0) ? "rad" : "deg");
    }
  }
}

int mx_parse_ascii(mx_ctx* c, const char* data, size_t size) {
  ascii_state st;
  memset(&st, 0, sizeof(st));
  st.c = c;
  st.d = data;
  st.n = size;
  st.current = -1;
  int ok = 1, refs = 0;
  for (;;) {
    int r = next_statement(&st);
    if (r < 0) {
      ok = 0;
      break;
    }
    if (r == 0) break;
    if (!st.tok_count) continue;
    const tok* cmd = &st.toks[0];
    if (teq(cmd, "createNode")) {
      ok = cmd_create_node(&st);
    } else if (teq(cmd, "setAttr")) {
      ok = cmd_set_attr(&st);
    } else if (teq(cmd, "connectAttr")) {
      ok = cmd_connect_attr(&st);
    } else if (teq(cmd, "parent")) {
      ok = cmd_parent(&st);
    } else if (teq(cmd, "select")) {
      for (size_t i = 1; i + 1 < st.tok_count; ++i)
        if (teq(&st.toks[i], "-ne") || teq(&st.toks[i], "-noExpand")) {
          int32_t k = node_of(&st, &st.toks[i + 1]);
          if (k < 0 && !c->failed) {
            size_t l;
            const char* nm = unescape(&st, &st.toks[i + 1], &l);
            while (nm && l && *nm == ':') ++nm, --l;
            k = nm ? mx_add_node(c, "", 0, nm, l, -1) : -1; /* a default node */
            if (k >= 0) c->scene->nodes[k].shared = 1;
          }
          st.current = k;
          break;
        }
    } else if (teq(cmd, "currentUnit")) {
      cmd_current_unit(&st);
    } else if (teq(cmd, "requires")) {
      if (st.tok_count >= 3 && teq(&st.toks[1], "maya") && st.toks[2].quoted)
        copy_tok(c->scene->version, sizeof(c->scene->version), &st.toks[2]);
    } else if (teq(cmd, "file")) {
      int r2 = 0;
      for (size_t i = 1; i < st.tok_count; ++i) r2 |= teq(&st.toks[i], "-r") || teq(&st.toks[i], "-reference");
      if (r2 && !refs++) mx_warn(c, "Maya ASCII: file references are not loaded");
    }
    if (!ok || c->failed) {
      ok = 0;
      break;
    }
  }
  mx_free(c->scene, st.toks);
  mx_free(c->scene, st.nums);
  mx_free(c->scene, st.sbuf);
  return ok;
}
