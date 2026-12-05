/*
 * mtlx_deep_graph.c - adversarially deep MaterialX input must not overflow
 * the stack: a long node chain is cut at the evaluator's depth limit (its far
 * end evaluates as zero), and over-deep XML element nesting fails to parse.
 * A short chain still evaluates exactly.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mtlx_doc.h"
#include "mtlx_eval.h"

static char *chain_doc(int n) {
  const size_t cap = (size_t)n * 200 + 1024;
  char *s = (char *)malloc(cap);
  if (!s) return NULL;
  size_t len = (size_t)snprintf(s, cap,
      "<?xml version=\"1.0\"?><materialx version=\"1.38\">"
      "<nodegraph name=\"g\"><position name=\"n0\" type=\"vector3\"/>");
  for (int i = 1; i < n; ++i)
    len += (size_t)snprintf(s + len, cap - len,
        "<multiply name=\"n%d\" type=\"vector3\"><input name=\"in1\" "
        "type=\"vector3\" nodename=\"n%d\"/><input name=\"in2\" type=\"float\" "
        "value=\"1\"/></multiply>", i, i - 1);
  snprintf(s + len, cap - len, "</nodegraph></materialx>");
  return s;
}

/* Evaluates the chain's last node at P = (1, 2, 3). Returns 0 on success. */
static int eval_chain(int n, MtlxValue *out) {
  char *xml = chain_doc(n);
  if (!xml) return 1;
  MtlxDoc *doc = mtlx_load_string(xml);
  free(xml);
  if (!doc) return 1;
  char name[32];
  snprintf(name, sizeof(name), "n%d", n - 1);
  const int g = 0;
  const int id = mtlx_find_node(doc, g, name);
  if (id < 0) { mtlx_free(doc); return 1; }
  ShadeContext ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.doc = doc;
  ctx.P = v3_make(1, 2, 3);
  ctx.Ns = ctx.Ng = v3_make(0, 0, 1);
  ctx.memo = (MtlxValue *)calloc((size_t)doc->nnode, sizeof(MtlxValue));
  ctx.memo_done = (char *)calloc((size_t)doc->nnode, 1);
  if (!ctx.memo || !ctx.memo_done) { mtlx_free(doc); return 1; }
  *out = mtlx_eval_node_test(&ctx, id);
  free(ctx.memo);
  free(ctx.memo_done);
  mtlx_free(doc);
  return 0;
}

int main(void) {
  MtlxValue v;
  /* Within the limit: exact. */
  if (eval_chain(100, &v) != 0) { fprintf(stderr, "short chain failed to load\n"); return 1; }
  if (v.v[0] != 1.0f || v.v[1] != 2.0f || v.v[2] != 3.0f) {
    fprintf(stderr, "short chain: got %g %g %g\n", v.v[0], v.v[1], v.v[2]);
    return 1;
  }
  if (mtlx_eval_depth_limit_hits() != 0) { fprintf(stderr, "short chain hit the depth limit\n"); return 1; }
  /* Far past it (~4 KB per level would need ~200 MB of stack). */
  if (eval_chain(50000, &v) != 0) { fprintf(stderr, "long chain failed to load\n"); return 1; }
  if (v.v[0] != 0.0f || mtlx_eval_depth_limit_hits() == 0) {
    fprintf(stderr, "long chain was not cut at the depth limit\n");
    return 1;
  }
  /* Element nesting far past the parser's limit is rejected. */
  const int depth = 200000;
  char *deep = (char *)malloc((size_t)depth * 7 + 128);
  if (!deep) return 1;
  size_t len = (size_t)sprintf(deep, "<materialx version=\"1.38\">");
  for (int i = 0; i < depth; ++i) { memcpy(deep + len, "<a>", 3); len += 3; }
  for (int i = 0; i < depth; ++i) { memcpy(deep + len, "</a>", 4); len += 4; }
  strcpy(deep + len, "</materialx>");
  MtlxDoc *doc = mtlx_load_string(deep);
  free(deep);
  if (doc) { fprintf(stderr, "over-deep XML was accepted\n"); mtlx_free(doc); return 1; }
  printf("mtlx deep graph: ok\n");
  return 0;
}
