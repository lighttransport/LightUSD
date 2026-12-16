/* SPDX-License-Identifier: Apache-2.0
 * Tests for the C11 bounded Pike-VM regex (src/c/simple-regex.{h,c}). */
#include "c/simple-regex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures = 0;
#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
      ++failures;                                                                        \
    }                                                                                    \
  } while (0)

static lu_view V(const char *s) { return lu_view_from_cstr(s); }

static lu_regex *compile(const char *pat, const lu_regex_limits *l) {
  lu_regex *re = NULL;
  char err[160];
  int rc = lu_regex_compile(V(pat), l, &re, err, sizeof err);
  if (rc != LU_OK) { fprintf(stderr, "compile(%s) failed: %s\n", pat, err); ++failures; return NULL; }
  return re;
}
static int compile_fails(const char *pat, const lu_regex_limits *l, int want) {
  lu_regex *re = (lu_regex *)1;
  char err[160];
  int rc = lu_regex_compile(V(pat), l, &re, err, sizeof err);
  int ok = rc == want && re == NULL && err[0] != '\0';
  if (!ok) fprintf(stderr, "compile(%s): rc=%d want=%d err='%s'\n", pat, rc, want, err);
  return ok;
}
/* search; returns 1/0/neg, stores the whole match in whole[] */
static int find(const char *pat, const char *text, char *whole, size_t cap) {
  lu_regex *re = compile(pat, NULL);
  if (!re) return -100;
  lu_regex_span sp[4];
  int rc = lu_regex_search(re, V(text), 0, sp, 4);
  if (rc == 1 && whole) {
    size_t n = sp[0].end - sp[0].begin;
    if (n >= cap) n = cap - 1;
    memcpy(whole, text + sp[0].begin, n);
    whole[n] = '\0';
  }
  lu_regex_destroy(re);
  return rc;
}
static int full(const char *pat, const char *text) {
  lu_regex *re = compile(pat, NULL);
  if (!re) return -100;
  int rc = lu_regex_full_match(re, V(text), NULL, 0);
  lu_regex_destroy(re);
  return rc;
}
static int is(const char *pat, const char *text, const char *want) {
  char w[256] = "";
  return find(pat, text, w, sizeof w) == 1 && strcmp(w, want) == 0;
}

int main(void) {
  /* literals, classes, anchors, escapes */
  CHECK(is("abc", "xxabcxx", "abc"));
  CHECK(find("abd", "xxabcxx", NULL, 0) == 0);
  CHECK(find("^ab", "abc", NULL, 0) == 1 && find("^bc", "abc", NULL, 0) == 0);
  CHECK(find("bc$", "abc", NULL, 0) == 1 && find("ab$", "abc", NULL, 0) == 0);
  CHECK(find("a.c", "abc", NULL, 0) == 1 && find("a.c", "a\nc", NULL, 0) == 0);
  CHECK(is("[a-c]+", "xxbcaz", "bca"));
  CHECK(is("[^a-c]+", "abxyc", "xy"));
  CHECK(is("[]a]+", "x]a]", "]a]"));
  CHECK(is("[\\d.]+", "v 12.5x", "12.5"));
  CHECK(is("\\d+", "ab 123 c", "123"));
  CHECK(is("\\w+", "  foo_1 ", "foo_1"));
  CHECK(find("\\s+$", "ab  \t", NULL, 0) == 1 && find("\\S+$", "ab  ", NULL, 0) == 0);
  CHECK(find("a\\.b", "a.b", NULL, 0) == 1 && find("a\\.b", "axb", NULL, 0) == 0);
  CHECK(find("\\bdef\\b", "x def y", NULL, 0) == 1 && find("\\bdef\\b", "undefined", NULL, 0) == 0);
  CHECK(find("\\Bef", "undefined", NULL, 0) == 1);
  /* alternation: leftmost-first */
  CHECK(is("a|ab", "ab", "a"));
  CHECK(is("(?:def|over|class)", "xx over", "over"));
  CHECK(full("a|ab", "ab") == 1);
  CHECK(full("abc", "abcd") == 0 && full("", "") == 1 && full("a*", "aaa") == 1);
  /* quantifiers */
  CHECK(is("a*", "baaa", ""));
  CHECK(is("a+", "baaa", "aaa"));
  CHECK(is("a+?", "baaa", "a"));
  CHECK(find("colou?r", "color", NULL, 0) == 1 && find("colou?r", "colour", NULL, 0) == 1);
  CHECK(is("a{2}", "aaa", "aa"));
  CHECK(is("a{2,}", "aaaa", "aaaa"));
  CHECK(is("a{1,3}", "aaaa", "aaa"));
  CHECK(is("a{1,3}?", "aaaa", "a"));
  CHECK(find("x{", "x{", NULL, 0) == 1 && find("a{,2}", "a{,2}", NULL, 0) == 1);
  /* captures + start offset iteration */
  {
    lu_regex *re = compile("apiSchemas\\s*=\\s*\\[([^\\]]*)\\]", NULL);
    lu_regex_span sp[2];
    const char *t = "prepend apiSchemas = [\"A\", \"B\"] x";
    CHECK(re && lu_regex_group_count(re) == 1);
    CHECK(lu_regex_search(re, V(t), 0, sp, 2) == 1);
    CHECK(sp[1].end - sp[1].begin == strlen("\"A\", \"B\"") && strncmp(t + sp[1].begin, "\"A\"", 3) == 0);
    lu_regex_destroy(re);

    lu_regex *name = compile("\"([A-Za-z0-9_:]+)\"", NULL);
    const char *text = "[\"A\", \"B:c\", \"D\"]";
    char got[64] = "";
    size_t at = 0;
    lu_regex_span n[2];
    while (name && lu_regex_search(name, V(text), at, n, 2) == 1) {
      strncat(got, text + n[1].begin, n[1].end - n[1].begin);
      strcat(got, ";");
      at = n[0].end;
    }
    CHECK(strcmp(got, "A;B:c;D;") == 0);
    lu_regex_destroy(name);
  }
  { /* unmatched optional group reports NPOS */
    lu_regex *re = compile("(a)|(b)", NULL);
    lu_regex_span sp[3];
    CHECK(lu_regex_search(re, V("b"), 0, sp, 3) == 1);
    CHECK(sp[1].begin == LU_REGEX_NPOS && sp[2].begin == 0 && sp[2].end == 1);
    lu_regex_destroy(re);
  }
  { /* property-header pattern from the SimReady corpus test */
    lu_regex *head = compile("^\\s*(?:(?:prepend|append)\\s+)?(?:(?:uniform|custom)\\s+)*"
                             "([A-Za-z0-9_]+(?:\\[\\])?)\\s+([A-Za-z_][A-Za-z0-9_:]*?)(\\.[A-Za-z]+)?\\s*$", NULL);
    lu_regex_span sp[4];
    const char *a = "    uniform token physics:approximation ";
    CHECK(head && lu_regex_search(head, V(a), 0, sp, 4) == 1);
    CHECK(strncmp(a + sp[1].begin, "token", 5) == 0 && sp[3].begin == LU_REGEX_NPOS);
    CHECK(sp[2].end - sp[2].begin == strlen("physics:approximation"));
    const char *b = "    float physics:mass.timeSamples";
    CHECK(lu_regex_search(head, V(b), 0, sp, 4) == 1 && strncmp(b + sp[3].begin, ".timeSamples", 12) == 0);
    CHECK(lu_regex_search(head, V("def Xform \"x\""), 0, sp, 4) == 0);
    lu_regex_destroy(head);
  }
  /* bad patterns: syntax -> INVALID_ARG, limits -> LIMIT */
  {
    const char *bad[] = {"(", ")", "[a", "*a", "a**", "a{2,1}", "\\", "(?=a)", "(a)\\1", "^*"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) CHECK(compile_fails(bad[i], NULL, LU_ERR_INVALID_ARG));
    lu_regex_limits l = lu_regex_limits_default();
    l.max_pattern = 8;
    CHECK(compile_fails("aaaaaaaaaaaa", &l, LU_ERR_LIMIT));
    CHECK(compile_fails("((a{1000}){1000}){1000}", NULL, LU_ERR_LIMIT));
    l = lu_regex_limits_default();
    l.max_depth = 4;
    CHECK(compile_fails("((((((a))))))", &l, LU_ERR_LIMIT));
    l = lu_regex_limits_default();
    l.max_groups = 2;
    CHECK(compile_fails("(a)(b)(c)", &l, LU_ERR_LIMIT));
  }
  { /* input cap */
    lu_regex_limits l = lu_regex_limits_default();
    l.max_input = 16;
    lu_regex *re = compile("a", &l);
    char big[18];
    memset(big, 'a', 17); big[17] = '\0';
    CHECK(re && lu_regex_search(re, V("aaaa"), 0, NULL, 0) == 1);
    CHECK(lu_regex_search(re, V(big), 0, NULL, 0) == LU_ERR_LIMIT);
    CHECK(lu_regex_full_match(re, V(big), NULL, 0) == LU_ERR_LIMIT);
    CHECK(lu_regex_search(re, V("aaaa"), 99, NULL, 0) == LU_ERR_INVALID_ARG);
    lu_regex_destroy(re);
  }
  CHECK(lu_regex_search(NULL, V("a"), 0, NULL, 0) == LU_ERR_INVALID_ARG);
  lu_regex_destroy(NULL);
  { /* pathological patterns stay linear; 200 KB input needs no recursion */
    clock_t t0 = clock();
    size_t n = 200000;
    char *text = (char *)malloc(n + 8);
    memset(text, 'a', n); text[n] = '\0';
    lu_view tv = {text, n};
    lu_regex *evil = compile("(a*)*b", NULL), *evil2 = compile("(a|aa)+$", NULL), *dot = compile(".*x", NULL);
    CHECK(evil && lu_regex_search(evil, tv, 0, NULL, 0) == 0);
    text[n] = '!'; text[n + 1] = '\0';
    lu_view tv2 = {text, n + 1};
    CHECK(evil2 && lu_regex_search(evil2, tv2, 0, NULL, 0) == 0);
    CHECK(dot && lu_regex_search(dot, tv, 0, NULL, 0) == 0);
    lu_regex_destroy(evil); lu_regex_destroy(evil2); lu_regex_destroy(dot);
    free(text);
    double sec = (double)(clock() - t0) / CLOCKS_PER_SEC;
    printf("pathological patterns over 200 KB input: %.3f s\n", sec);
    CHECK(sec < 20.0);
  }
  if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
  puts("C11 regex tests passed");
  return 0;
}
