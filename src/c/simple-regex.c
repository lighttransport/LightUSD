/* SPDX-License-Identifier: Apache-2.0
 * Copyright 2024-Present Light Transport Entertainment Inc.
 *
 * simple-regex.c -- bounded C11 Pike-VM regular expressions (see
 * simple-regex.h for the contract, syntax and limits).
 *
 * Pipeline: pattern --parse--> node tree --gen--> VM program --Pike VM--> match.
 * The VM keeps one thread per program counter (a sparse set), so a run costs
 * O(input * program) time and O(program * groups) memory regardless of the
 * pattern; there is no backtracking. Thread priority gives Perl-style
 * leftmost-first results.
 */

#include "simple-regex.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  OP_CHAR, OP_ANY, OP_CLASS, OP_SPLIT, OP_JMP, OP_SAVE,
  OP_BOL, OP_EOL, OP_WORDB, OP_NOTWORDB, OP_MATCH
};

typedef struct inst {
  uint8_t op, c;
  uint32_t x, y; /* SPLIT: preferred x, other y; JMP: x; SAVE: slot x; CLASS: index x */
} inst;

typedef struct cclass {
  uint8_t bits[32];
} cclass;

struct lu_regex {
  inst *prog;
  size_t nprog;
  cclass *classes;
  size_t nclasses;
  size_t groups;
  lu_regex_limits lim;
};

#define REGEX_INF 0xFFFFFFFFu

/* ------------------------------------------------------------------ */
/* small growable array                                                 */
/* ------------------------------------------------------------------ */

typedef struct vec {
  void *data;
  size_t len, cap;
} vec;

static int vec_push(vec *v, size_t elem, const void *item) {
  if (v->len == v->cap) {
    size_t ncap = v->cap ? v->cap * 2 : 16;
    if (ncap < v->cap || ncap > SIZE_MAX / elem) return 0;
    void *p = realloc(v->data, ncap * elem);
    if (!p) return 0;
    v->data = p;
    v->cap = ncap;
  }
  memcpy((char *)v->data + v->len * elem, item, elem);
  v->len++;
  return 1;
}

static void cclass_set_range(cclass *s, unsigned lo, unsigned hi) {
  for (unsigned c = lo; c <= hi; ++c) s->bits[c >> 3] |= (uint8_t)(1u << (c & 7));
}
static int cclass_test(const cclass *s, unsigned c) { return (s->bits[c >> 3] >> (c & 7)) & 1; }
static void cclass_flip(cclass *s) {
  for (size_t i = 0; i < sizeof s->bits; ++i) s->bits[i] = (uint8_t)~s->bits[i];
}
static void cclass_or(cclass *d, const cclass *s) {
  for (size_t i = 0; i < sizeof d->bits; ++i) d->bits[i] |= s->bits[i];
}

static int is_word(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

lu_regex_limits lu_regex_limits_default(void) {
  lu_regex_limits l;
  l.max_pattern = 1024;
  l.max_program = 4096;
  l.max_nodes = 4096;
  l.max_depth = 64;
  l.max_groups = 31;
  l.max_repeat = 1000;
  l.max_input = (size_t)1 << 20;
  return l;
}

/* ------------------------------------------------------------------ */
/* parser                                                               */
/* ------------------------------------------------------------------ */

enum {
  NK_EMPTY, NK_LIT, NK_DOT, NK_CLS, NK_BOL, NK_EOL, NK_WORDB, NK_NOTWORDB,
  NK_CAT, NK_ALT, NK_REP, NK_GROUP
};

typedef struct node {
  uint8_t kind, c, greedy;
  int32_t cap; /* NK_GROUP: capture index, -1 = non-capturing */
  uint32_t cls, min, max, kid_begin, kid_count;
} node;

typedef struct parser {
  const char *pat;
  size_t len, i, depth, groups;
  lu_regex_limits lim;
  int status;
  char err[128];
  vec nodes, kids, items, classes;
  uint32_t root;
} parser;

static int pfail(parser *p, int status, const char *msg) {
  if (p->status == 0) {
    p->status = status;
    snprintf(p->err, sizeof p->err, "%s at offset %zu", msg, p->i);
  }
  return 0;
}
static int poom(parser *p) { return pfail(p, LU_ERR_OUT_OF_MEMORY, "out of memory"); }

static int new_node(parser *p, node n, uint32_t *out) {
  if (p->nodes.len >= p->lim.max_nodes) return pfail(p, LU_ERR_LIMIT, "pattern too complex (node limit)");
  if (!vec_push(&p->nodes, sizeof(node), &n)) return poom(p);
  *out = (uint32_t)(p->nodes.len - 1);
  return 1;
}
static node *node_at(parser *p, uint32_t id) { return &((node *)p->nodes.data)[id]; }

static int more(const parser *p) { return p->i < p->len; }

/* Turn items[base..] into one node: the single item itself, or a NK_CAT /
 * NK_ALT / NK_EMPTY node owning a copy of the item ids. */
static int finish_list(parser *p, size_t base, uint8_t kind, uint32_t *out) {
  size_t count = p->items.len - base;
  const uint32_t *items = (const uint32_t *)p->items.data + base;
  if (count == 1) {
    *out = items[0];
    p->items.len = base;
    return 1;
  }
  node n;
  memset(&n, 0, sizeof n);
  n.kind = count == 0 ? NK_EMPTY : kind;
  n.greedy = 1;
  n.cap = -1;
  n.kid_begin = (uint32_t)p->kids.len;
  n.kid_count = (uint32_t)count;
  for (size_t k = 0; k < count; ++k)
    if (!vec_push(&p->kids, sizeof(uint32_t), &items[k])) return poom(p);
  p->items.len = base;
  return new_node(p, n, out);
}

static int parse_alt(parser *p, uint32_t *out);

static int parse_number(parser *p, uint32_t *v) {
  size_t s = p->i;
  uint64_t x = 0;
  while (more(p) && p->pat[p->i] >= '0' && p->pat[p->i] <= '9') {
    x = x * 10 + (uint64_t)(p->pat[p->i] - '0');
    if (x > p->lim.max_repeat) return pfail(p, LU_ERR_LIMIT, "repeat count too large");
    ++p->i;
  }
  if (p->i == s) return pfail(p, LU_ERR_INVALID_ARG, "expected number in {}");
  *v = (uint32_t)x;
  return 1;
}

static int is_class_escape(char e) {
  return e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S';
}
static void add_escape_class(cclass *s, char e) {
  cclass t;
  memset(&t, 0, sizeof t);
  if (e == 'd' || e == 'D') {
    cclass_set_range(&t, '0', '9');
  } else if (e == 'w' || e == 'W') {
    for (unsigned c = 0; c < 256; ++c)
      if (is_word((unsigned char)c)) cclass_set_range(&t, c, c);
  } else {
    static const char ws[] = {' ', '\t', '\n', '\r', '\f', '\v'};
    for (size_t k = 0; k < sizeof ws; ++k) cclass_set_range(&t, (unsigned char)ws[k], (unsigned char)ws[k]);
  }
  if (e == 'D' || e == 'W' || e == 'S') cclass_flip(&t);
  cclass_or(s, &t);
}
static int control_escape(char e, uint8_t *c) {
  switch (e) {
    case 'n': *c = '\n'; return 1;
    case 'r': *c = '\r'; return 1;
    case 't': *c = '\t'; return 1;
    case 'f': *c = '\f'; return 1;
    case 'v': *c = '\v'; return 1;
    default: return 0;
  }
}

static int add_class_node(parser *p, const cclass *set, uint32_t *out) {
  if (p->classes.len >= 256) return pfail(p, LU_ERR_LIMIT, "too many character classes");
  if (!vec_push(&p->classes, sizeof(cclass), set)) return poom(p);
  node n;
  memset(&n, 0, sizeof n);
  n.kind = NK_CLS;
  n.greedy = 1;
  n.cap = -1;
  n.cls = (uint32_t)(p->classes.len - 1);
  return new_node(p, n, out);
}

static int parse_class(parser *p, uint32_t *out) {
  ++p->i; /* '[' */
  cclass set;
  memset(&set, 0, sizeof set);
  int neg = 0, first = 1;
  if (more(p) && p->pat[p->i] == '^') { neg = 1; ++p->i; }
  for (;;) {
    if (!more(p)) return pfail(p, LU_ERR_INVALID_ARG, "unterminated [");
    char ch = p->pat[p->i];
    if (ch == ']' && !first) { ++p->i; break; }
    first = 0;
    ++p->i;
    int lo;
    if (ch == '\\') {
      if (!more(p)) return pfail(p, LU_ERR_INVALID_ARG, "trailing backslash");
      char e = p->pat[p->i++];
      if (is_class_escape(e)) { add_escape_class(&set, e); continue; }
      uint8_t c;
      lo = control_escape(e, &c) ? c : (unsigned char)e;
    } else {
      lo = (unsigned char)ch;
    }
    int hi = lo;
    if (p->i + 1 < p->len && p->pat[p->i] == '-' && p->pat[p->i + 1] != ']') {
      ++p->i;
      char h = p->pat[p->i++];
      if (h == '\\') {
        if (!more(p)) return pfail(p, LU_ERR_INVALID_ARG, "trailing backslash");
        char e = p->pat[p->i++];
        if (is_class_escape(e)) return pfail(p, LU_ERR_INVALID_ARG, "class escape cannot end a range");
        uint8_t c;
        hi = control_escape(e, &c) ? c : (unsigned char)e;
      } else {
        hi = (unsigned char)h;
      }
      if (hi < lo) return pfail(p, LU_ERR_INVALID_ARG, "bad class range");
    }
    cclass_set_range(&set, (unsigned)lo, (unsigned)hi);
  }
  if (neg) cclass_flip(&set);
  return add_class_node(p, &set, out);
}

static int simple_node(parser *p, uint8_t kind, uint8_t c, uint32_t *out) {
  node n;
  memset(&n, 0, sizeof n);
  n.kind = kind;
  n.c = c;
  n.greedy = 1;
  n.cap = -1;
  return new_node(p, n, out);
}

static int parse_atom(parser *p, uint32_t *out) {
  char ch = p->pat[p->i];
  switch (ch) {
    case '(': {
      ++p->i;
      int32_t cap = -1;
      if (p->i + 1 < p->len && p->pat[p->i] == '?') {
        if (p->pat[p->i + 1] != ':') return pfail(p, LU_ERR_INVALID_ARG, "unsupported group syntax");
        p->i += 2;
      } else {
        if (p->groups >= p->lim.max_groups) return pfail(p, LU_ERR_LIMIT, "too many capture groups");
        cap = (int32_t)(++p->groups);
      }
      uint32_t inner;
      if (!parse_alt(p, &inner)) return 0;
      if (!more(p) || p->pat[p->i] != ')') return pfail(p, LU_ERR_INVALID_ARG, "missing ')'");
      ++p->i;
      node n;
      memset(&n, 0, sizeof n);
      n.kind = NK_GROUP;
      n.greedy = 1;
      n.cap = cap;
      n.kid_begin = (uint32_t)p->kids.len;
      n.kid_count = 1;
      if (!vec_push(&p->kids, sizeof(uint32_t), &inner)) return poom(p);
      return new_node(p, n, out);
    }
    case '[': return parse_class(p, out);
    case '.': ++p->i; return simple_node(p, NK_DOT, 0, out);
    case '^': ++p->i; return simple_node(p, NK_BOL, 0, out);
    case '$': ++p->i; return simple_node(p, NK_EOL, 0, out);
    case '*': case '+': case '?': return pfail(p, LU_ERR_INVALID_ARG, "nothing to repeat");
    case '\\': {
      ++p->i;
      if (!more(p)) return pfail(p, LU_ERR_INVALID_ARG, "trailing backslash");
      char e = p->pat[p->i++];
      if (is_class_escape(e)) {
        cclass s;
        memset(&s, 0, sizeof s);
        add_escape_class(&s, e);
        return add_class_node(p, &s, out);
      }
      if (e == 'b') return simple_node(p, NK_WORDB, 0, out);
      if (e == 'B') return simple_node(p, NK_NOTWORDB, 0, out);
      if (e >= '1' && e <= '9') return pfail(p, LU_ERR_INVALID_ARG, "backreferences are not supported");
      uint8_t c;
      return simple_node(p, NK_LIT, control_escape(e, &c) ? c : (uint8_t)e, out);
    }
    default:
      ++p->i;
      return simple_node(p, NK_LIT, (uint8_t)ch, out);
  }
}

static int parse_repeat(parser *p, uint32_t *out) {
  uint32_t atom;
  if (!parse_atom(p, &atom)) return 0;
  if (!more(p)) { *out = atom; return 1; }
  uint32_t mn, mx;
  char q = p->pat[p->i];
  if (q == '*') { mn = 0; mx = REGEX_INF; ++p->i; }
  else if (q == '+') { mn = 1; mx = REGEX_INF; ++p->i; }
  else if (q == '?') { mn = 0; mx = 1; ++p->i; }
  else if (q == '{') {
    size_t save = p->i;
    ++p->i;
    if (!more(p) || p->pat[p->i] < '0' || p->pat[p->i] > '9') { /* literal '{' */
      p->i = save;
      *out = atom;
      return 1;
    }
    if (!parse_number(p, &mn)) return 0;
    mx = mn;
    if (more(p) && p->pat[p->i] == ',') {
      ++p->i;
      if (more(p) && p->pat[p->i] == '}') mx = REGEX_INF;
      else if (!parse_number(p, &mx)) return 0;
    }
    if (!more(p) || p->pat[p->i] != '}') return pfail(p, LU_ERR_INVALID_ARG, "unterminated {}");
    ++p->i;
    if (mx != REGEX_INF && mx < mn) return pfail(p, LU_ERR_INVALID_ARG, "bad repeat range");
  } else {
    *out = atom;
    return 1;
  }
  node n;
  memset(&n, 0, sizeof n);
  n.kind = NK_REP;
  n.cap = -1;
  n.min = mn;
  n.max = mx;
  n.greedy = 1;
  n.kid_begin = (uint32_t)p->kids.len;
  n.kid_count = 1;
  if (!vec_push(&p->kids, sizeof(uint32_t), &atom)) return poom(p);
  if (more(p) && p->pat[p->i] == '?') { n.greedy = 0; ++p->i; }
  if (more(p) && (p->pat[p->i] == '*' || p->pat[p->i] == '+' || p->pat[p->i] == '?'))
    return pfail(p, LU_ERR_INVALID_ARG, "nothing to repeat");
  uint8_t ak = node_at(p, atom)->kind;
  if (ak == NK_BOL || ak == NK_EOL || ak == NK_WORDB || ak == NK_NOTWORDB)
    return pfail(p, LU_ERR_INVALID_ARG, "cannot repeat an assertion");
  return new_node(p, n, out);
}

static int parse_cat(parser *p, uint32_t *out) {
  size_t base = p->items.len;
  while (more(p) && p->pat[p->i] != '|' && p->pat[p->i] != ')') {
    uint32_t a;
    if (!parse_repeat(p, &a)) return 0;
    if (!vec_push(&p->items, sizeof(uint32_t), &a)) return poom(p);
  }
  return finish_list(p, base, NK_CAT, out);
}

static int parse_alt(parser *p, uint32_t *out) {
  if (++p->depth > p->lim.max_depth) return pfail(p, LU_ERR_LIMIT, "groups nested too deeply");
  size_t base = p->items.len;
  for (;;) {
    uint32_t c;
    if (!parse_cat(p, &c)) return 0;
    if (!vec_push(&p->items, sizeof(uint32_t), &c)) return poom(p);
    if (more(p) && p->pat[p->i] == '|') { ++p->i; continue; }
    break;
  }
  --p->depth;
  return finish_list(p, base, NK_ALT, out);
}

/* ------------------------------------------------------------------ */
/* program generation                                                   */
/* ------------------------------------------------------------------ */

typedef struct gen {
  parser *ps;
  vec prog;
  int status;
  char err[128];
} gen;

static int emit(gen *g, uint8_t op, uint32_t x, uint32_t y, uint8_t c) {
  if (g->prog.len >= g->ps->lim.max_program) {
    if (!g->status) {
      g->status = LU_ERR_LIMIT;
      snprintf(g->err, sizeof g->err, "pattern too complex (program limit)");
    }
    return 0;
  }
  inst in;
  in.op = op;
  in.c = c;
  in.x = x;
  in.y = y;
  if (!vec_push(&g->prog, sizeof in, &in)) {
    if (!g->status) {
      g->status = LU_ERR_OUT_OF_MEMORY;
      snprintf(g->err, sizeof g->err, "out of memory");
    }
    return 0;
  }
  return 1;
}
static uint32_t gen_pc(const gen *g) { return (uint32_t)g->prog.len; }
static inst *gen_inst(gen *g, uint32_t pc) { return &((inst *)g->prog.data)[pc]; }

static int gen_node(gen *g, uint32_t id);

static void set_split(gen *g, uint32_t at, int greedy, uint32_t body, uint32_t exit_pc) {
  gen_inst(g, at)->x = greedy ? body : exit_pc;
  gen_inst(g, at)->y = greedy ? exit_pc : body;
}

static int gen_rep(gen *g, const node *n) {
  const uint32_t child = ((const uint32_t *)g->ps->kids.data)[n->kid_begin];
  for (uint32_t k = 0; k < n->min; ++k)
    if (!gen_node(g, child)) return 0;
  if (n->max == REGEX_INF) { /* L: split body,exit ; body: x ; jmp L ; exit: */
    uint32_t l = gen_pc(g);
    if (!emit(g, OP_SPLIT, 0, 0, 0)) return 0;
    uint32_t body = gen_pc(g);
    if (!gen_node(g, child)) return 0;
    if (!emit(g, OP_JMP, l, 0, 0)) return 0;
    set_split(g, l, n->greedy, body, gen_pc(g));
    return 1;
  }
  /* (max-min) nested optionals (x(x(x)?)?)?; splits are chained through y. */
  uint32_t last = 0; /* pc+1 of the previous split, 0 = none (pc 0 is SAVE) */
  for (uint32_t k = n->min; k < n->max; ++k) {
    uint32_t s = gen_pc(g);
    if (!emit(g, OP_SPLIT, 0, last, 0)) return 0;
    last = s + 1;
    if (!gen_node(g, child)) return 0;
  }
  uint32_t exit_pc = gen_pc(g);
  while (last) {
    uint32_t s = last - 1;
    last = gen_inst(g, s)->y;
    set_split(g, s, n->greedy, s + 1, exit_pc);
  }
  return 1;
}

static int gen_node(gen *g, uint32_t id) {
  const node n = ((const node *)g->ps->nodes.data)[id];
  const uint32_t *kids = (const uint32_t *)g->ps->kids.data + n.kid_begin;
  switch (n.kind) {
    case NK_EMPTY: return 1;
    case NK_LIT: return emit(g, OP_CHAR, 0, 0, n.c);
    case NK_DOT: return emit(g, OP_ANY, 0, 0, 0);
    case NK_CLS: return emit(g, OP_CLASS, n.cls, 0, 0);
    case NK_BOL: return emit(g, OP_BOL, 0, 0, 0);
    case NK_EOL: return emit(g, OP_EOL, 0, 0, 0);
    case NK_WORDB: return emit(g, OP_WORDB, 0, 0, 0);
    case NK_NOTWORDB: return emit(g, OP_NOTWORDB, 0, 0, 0);
    case NK_CAT:
      for (uint32_t k = 0; k < n.kid_count; ++k)
        if (!gen_node(g, ((const uint32_t *)g->ps->kids.data)[n.kid_begin + k])) return 0;
      return 1;
    case NK_ALT: {
      uint32_t last_jmp = 0; /* jmps chained through x as pc+1; patched to the end */
      for (uint32_t k = 0; k < n.kid_count; ++k) {
        int last = k + 1 == n.kid_count;
        uint32_t split = 0;
        if (!last) {
          split = gen_pc(g);
          if (!emit(g, OP_SPLIT, 0, 0, 0)) return 0;
          gen_inst(g, split)->x = gen_pc(g);
        }
        if (!gen_node(g, ((const uint32_t *)g->ps->kids.data)[n.kid_begin + k])) return 0;
        if (!last) {
          uint32_t j = gen_pc(g);
          if (!emit(g, OP_JMP, last_jmp, 0, 0)) return 0;
          last_jmp = j + 1;
          gen_inst(g, split)->y = gen_pc(g);
        }
      }
      uint32_t end = gen_pc(g);
      while (last_jmp) {
        uint32_t j = last_jmp - 1;
        last_jmp = gen_inst(g, j)->x;
        gen_inst(g, j)->x = end;
      }
      return 1;
    }
    case NK_GROUP:
      if (n.cap < 0) return gen_node(g, kids[0]);
      if (!emit(g, OP_SAVE, (uint32_t)(2 * n.cap), 0, 0)) return 0;
      if (!gen_node(g, kids[0])) return 0;
      return emit(g, OP_SAVE, (uint32_t)(2 * n.cap + 1), 0, 0);
    case NK_REP: return gen_rep(g, &n);
    default: return 0;
  }
}

/* ------------------------------------------------------------------ */
/* compile / destroy                                                    */
/* ------------------------------------------------------------------ */

static void copy_err(char *err, size_t cap, const char *msg) {
  if (!err || !cap) return;
  size_t n = strlen(msg);
  if (n >= cap) n = cap - 1;
  memcpy(err, msg, n);
  err[n] = '\0';
}

static size_t or_default(size_t v, size_t d) { return v ? v : d; }

int lu_regex_compile(lu_view pattern, const lu_regex_limits *limits, lu_regex **out,
                     char *err, size_t err_cap) {
  if (err && err_cap) err[0] = '\0';
  if (!out || (!pattern.data && pattern.len)) return LU_ERR_INVALID_ARG;
  *out = NULL;
  lu_regex_limits d = lu_regex_limits_default(), l = d;
  if (limits) {
    l.max_pattern = or_default(limits->max_pattern, d.max_pattern);
    l.max_program = or_default(limits->max_program, d.max_program);
    l.max_nodes = or_default(limits->max_nodes, d.max_nodes);
    l.max_depth = or_default(limits->max_depth, d.max_depth);
    l.max_groups = or_default(limits->max_groups, d.max_groups);
    l.max_repeat = or_default(limits->max_repeat, d.max_repeat);
    l.max_input = or_default(limits->max_input, d.max_input);
  }
  /* Capture slots are 2*(groups+1) and node/program ids are 32-bit. */
  if (l.max_groups > 255) l.max_groups = 255;
  if (l.max_depth > 1024) l.max_depth = 1024; /* parser/generator recurse per group level */
  if (l.max_program > 0x7fffffffu) l.max_program = 0x7fffffffu;
  if (l.max_nodes > 0x7fffffffu) l.max_nodes = 0x7fffffffu;

  parser p;
  memset(&p, 0, sizeof p);
  p.pat = pattern.data;
  p.len = pattern.len;
  p.lim = l;
  gen g;
  memset(&g, 0, sizeof g);
  g.ps = &p;
  int status = LU_OK;
  lu_regex *re = NULL;

  if (p.len > l.max_pattern) {
    p.status = LU_ERR_LIMIT;
    snprintf(p.err, sizeof p.err, "pattern too long");
  } else if (parse_alt(&p, &p.root) && p.i != p.len) {
    pfail(&p, LU_ERR_INVALID_ARG, "unmatched ')'");
  }
  if (p.status) {
    status = p.status;
    copy_err(err, err_cap, p.err);
    goto done;
  }
  if (!emit(&g, OP_SAVE, 0, 0, 0) || !gen_node(&g, p.root) || !emit(&g, OP_SAVE, 1, 0, 0) ||
      !emit(&g, OP_MATCH, 0, 0, 0)) {
    status = g.status ? g.status : LU_ERR_INTERNAL;
    copy_err(err, err_cap, g.status ? g.err : "internal error");
    goto done;
  }
  re = (lu_regex *)calloc(1, sizeof *re);
  if (!re) { status = LU_ERR_OUT_OF_MEMORY; copy_err(err, err_cap, "out of memory"); goto done; }
  re->nprog = g.prog.len;
  re->prog = (inst *)g.prog.data;
  g.prog.data = NULL;
  re->nclasses = p.classes.len;
  if (p.classes.len) {
    re->classes = (cclass *)p.classes.data;
    p.classes.data = NULL;
  }
  re->groups = p.groups;
  re->lim = l;
  *out = re;

done:
  free(p.nodes.data);
  free(p.kids.data);
  free(p.items.data);
  free(p.classes.data);
  free(g.prog.data);
  return status;
}

void lu_regex_destroy(lu_regex *re) {
  if (!re) return;
  free(re->prog);
  free(re->classes);
  free(re);
}

size_t lu_regex_group_count(const lu_regex *re) { return re ? re->groups : 0; }

/* ------------------------------------------------------------------ */
/* Pike VM                                                              */
/* ------------------------------------------------------------------ */

typedef struct tlist {
  uint32_t *dense, *sparse; /* sparse set of visited pcs */
  uint32_t *pcs;            /* consuming / match threads in priority order */
  size_t *caps;             /* npcs * slots */
  size_t count, npcs;
} tlist;

typedef struct frame {
  uint32_t pc;
  int32_t slot; /* >= 0: restore work[slot] = old; < 0: explore pc */
  size_t old;
} frame;

static int tl_seen(const tlist *l, uint32_t pc) {
  return l->sparse[pc] < l->count && l->dense[l->sparse[pc]] == pc;
}
static void tl_mark(tlist *l, uint32_t pc) {
  l->sparse[pc] = (uint32_t)l->count;
  l->dense[l->count++] = pc;
}
static void tl_clear(tlist *l) { l->count = 0; l->npcs = 0; }

static int assertion_holds(uint8_t op, const char *t, size_t n, size_t pos) {
  switch (op) {
    case OP_BOL: return pos == 0;
    case OP_EOL: return pos == n;
    case OP_WORDB:
    case OP_NOTWORDB: {
      int a = pos > 0 && is_word((unsigned char)t[pos - 1]);
      int b = pos < n && is_word((unsigned char)t[pos]);
      return (a != b) == (op == OP_WORDB);
    }
    default: return 0;
  }
}

/* Follow epsilon edges from pc0 with an explicit stack, appending consuming
 * threads (with a snapshot of `work`) to `list` in priority order. The stack
 * never exceeds 3 * nprog + 1 frames: each pc is expanded at most once. */
static void add_thread(const lu_regex *re, tlist *list, uint32_t pc0, const char *t, size_t n,
                       size_t pos, size_t *work, frame *stack, size_t slots) {
  size_t sp = 0;
  stack[sp++] = (frame){pc0, -1, 0};
  while (sp) {
    frame f = stack[--sp];
    if (f.slot >= 0) { work[f.slot] = f.old; continue; }
    uint32_t pc = f.pc;
    if (tl_seen(list, pc)) continue;
    tl_mark(list, pc);
    const inst *in = &re->prog[pc];
    switch (in->op) {
      case OP_JMP: stack[sp++] = (frame){in->x, -1, 0}; break;
      case OP_SPLIT:
        stack[sp++] = (frame){in->y, -1, 0};
        stack[sp++] = (frame){in->x, -1, 0}; /* popped first: higher priority */
        break;
      case OP_SAVE: {
        size_t s = in->x;
        if (s < slots) {
          stack[sp++] = (frame){0, (int32_t)s, work[s]};
          work[s] = pos;
        }
        stack[sp++] = (frame){pc + 1, -1, 0};
        break;
      }
      case OP_BOL: case OP_EOL: case OP_WORDB: case OP_NOTWORDB:
        if (assertion_holds(in->op, t, n, pos)) stack[sp++] = (frame){pc + 1, -1, 0};
        break;
      default: { /* OP_CHAR OP_ANY OP_CLASS OP_MATCH */
        size_t idx = list->npcs++;
        list->pcs[idx] = pc;
        memcpy(&list->caps[idx * slots], work, slots * sizeof(size_t));
        break;
      }
    }
  }
}

static int run(const lu_regex *re, lu_view text, size_t start, int full, lu_regex_span *spans,
               size_t span_cap) {
  if (!re) return LU_ERR_INVALID_ARG;
  if (text.len > re->lim.max_input) return LU_ERR_LIMIT;
  if ((!text.data && text.len) || start > text.len) return LU_ERR_INVALID_ARG;
  const char *t = text.data ? text.data : "";
  const size_t n = text.len, np = re->nprog, slots = 2 * (re->groups + 1);

  /* One arena: 2 lists (dense, sparse, pcs, caps), work, best, stack. */
  size_t per_list_u32 = 3 * np;
  size_t per_list_caps = np * slots;
  size_t stack_frames = 3 * np + 4;
  if (np > SIZE_MAX / 16 / (slots + 4)) return LU_ERR_LIMIT;
  size_t bytes = 2 * per_list_u32 * sizeof(uint32_t) + (2 * per_list_caps + 2 * slots) * sizeof(size_t) +
                 stack_frames * sizeof(frame) + 64;
  char *arena = (char *)malloc(bytes);
  if (!arena) return LU_ERR_OUT_OF_MEMORY;

  /* Carve (largest alignment first). */
  char *cursor = arena;
  frame *stack = (frame *)cursor; cursor += stack_frames * sizeof(frame);
  size_t *work = (size_t *)cursor; cursor += slots * sizeof(size_t);
  size_t *best = (size_t *)cursor; cursor += slots * sizeof(size_t);
  tlist la, lb;
  la.caps = (size_t *)cursor; cursor += per_list_caps * sizeof(size_t);
  lb.caps = (size_t *)cursor; cursor += per_list_caps * sizeof(size_t);
  la.dense = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  la.sparse = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  la.pcs = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  lb.dense = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  lb.sparse = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  lb.pcs = (uint32_t *)cursor; cursor += np * sizeof(uint32_t);
  memset(la.sparse, 0, np * sizeof(uint32_t));
  memset(lb.sparse, 0, np * sizeof(uint32_t));
  tl_clear(&la);
  tl_clear(&lb);
  tlist *cur = &la, *nxt = &lb;
  int matched = 0;

  for (size_t pos = start;; ++pos) {
    if (!matched && (!full || pos == start)) {
      for (size_t s = 0; s < slots; ++s) work[s] = LU_REGEX_NPOS;
      add_thread(re, cur, 0, t, n, pos, work, stack, slots);
    }
    if (cur->npcs == 0) {
      if (matched || full || pos >= n) break;
      tl_clear(cur);
      continue;
    }
    tl_clear(nxt);
    const int have = pos < n;
    const unsigned char ch = have ? (unsigned char)t[pos] : 0;
    for (size_t i = 0; i < cur->npcs; ++i) {
      const inst *in = &re->prog[cur->pcs[i]];
      int ok = 0;
      switch (in->op) {
        case OP_CHAR: ok = have && ch == in->c; break;
        case OP_ANY: ok = have && ch != '\n'; break;
        case OP_CLASS: ok = have && cclass_test(&re->classes[in->x], ch); break;
        case OP_MATCH:
          if (!full || pos == n) {
            memcpy(best, &cur->caps[i * slots], slots * sizeof(size_t));
            matched = 1;
            i = cur->npcs; /* drop lower-priority threads */
          }
          break;
        default: break;
      }
      if (ok) {
        memcpy(work, &cur->caps[i * slots], slots * sizeof(size_t));
        add_thread(re, nxt, cur->pcs[i] + 1, t, n, pos + 1, work, stack, slots);
      }
    }
    tlist *tmp = cur; /* cur keeps its visited marks: the next start thread dedupes against them */
    cur = nxt;
    nxt = tmp;
    if (pos >= n) break;
  }

  if (matched && spans) {
    size_t groups = re->groups + 1;
    for (size_t g = 0; g < span_cap && g < groups; ++g) {
      size_t b = best[2 * g], e = best[2 * g + 1];
      if (b != LU_REGEX_NPOS && e != LU_REGEX_NPOS && e >= b) {
        spans[g].begin = b;
        spans[g].end = e;
      } else {
        spans[g].begin = spans[g].end = LU_REGEX_NPOS;
      }
    }
  }
  free(arena);
  return matched ? 1 : 0;
}

int lu_regex_search(const lu_regex *re, lu_view text, size_t start, lu_regex_span *spans,
                    size_t span_cap) {
  return run(re, text, start, 0, spans, span_cap);
}

int lu_regex_full_match(const lu_regex *re, lu_view text, lu_regex_span *spans, size_t span_cap) {
  return run(re, text, 0, 1, spans, span_cap);
}
