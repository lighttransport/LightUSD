/* SPDX-License-Identifier: Apache-2.0
 * Copyright 2024-Present Light Transport Entertainment Inc.
 *
 * simple-regex.h -- bounded C11 regular-expression engine (Pike VM).
 *
 * Replacement for std::regex / <regex.h> in USD text tooling:
 *   time   O(input * program)   Thompson/Pike simulation: no backtracking and
 *                               no exponential blowup on hostile patterns
 *   memory O(program * groups)  fixed by lu_regex_limits (compile-time caps)
 *   stack  bounded              matching uses explicit stacks, never recursion
 *                               proportional to the input; the pattern parser
 *                               recurses only to the group nesting limit
 *   input  capped               text longer than limits.max_input is rejected
 *                               (LU_ERR_LIMIT) instead of scanned
 * A compiled lu_regex is immutable: any number of threads may match with one
 * concurrently (each call uses private scratch memory).
 *
 * Syntax (ECMAScript/Perl-like subset, byte oriented):
 *   literals, '.'            (any byte except '\n')
 *   [abc] [a-z] [^...]       classes with ranges; \d \w \s allowed inside
 *   \d \D \w \W \s \S        classes;  \b \B word boundary;  \n \r \t \f \v
 *   \<punct>                 escaped literal
 *   ^ $                      start / end of the text (not line based)
 *   ( ... )  (?: ... )       capturing / non-capturing group
 *   a|b                      alternation (leftmost-first, Perl semantics)
 *   * + ? {n} {n,} {n,m}     greedy repeat; add '?' for lazy (*?, {2,}? ...)
 * Not supported (compile error): backreferences, lookaround, named groups,
 * flags, Unicode classes.
 */

#ifndef LIGHTUSD_C_SIMPLE_REGEX_H_
#define LIGHTUSD_C_SIMPLE_REGEX_H_

#include "lightusd-core-c.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lu_regex lu_regex;

typedef struct lu_regex_limits {
  size_t max_pattern; /* pattern bytes                        (default 1024) */
  size_t max_program; /* VM instructions after {n,m} expansion (default 4096) */
  size_t max_nodes;   /* parse-tree nodes                      (default 4096) */
  size_t max_depth;   /* group nesting                         (default 64)   */
  size_t max_groups;  /* capture groups, excluding group 0     (default 31)   */
  size_t max_repeat;  /* largest {n,m} bound                   (default 1000) */
  size_t max_input;   /* text bytes accepted by match calls    (default 1 MiB)*/
} lu_regex_limits;

/* The default limits above. */
LU_CORE_API lu_regex_limits lu_regex_limits_default(void);

/* One capture group's byte range. begin == LU_REGEX_NPOS means the group did
 * not participate in the match. */
#define LU_REGEX_NPOS ((size_t)-1)
typedef struct lu_regex_span {
  size_t begin;
  size_t end;
} lu_regex_span;

/* Compile `pattern`. `limits` may be NULL for the defaults; a zero field also
 * selects its default (max_groups is capped at 255, max_depth at 1024).
 * Returns LU_OK, LU_ERR_INVALID_ARG (bad syntax / unsupported feature),
 * LU_ERR_LIMIT (pattern exceeds `limits`) or LU_ERR_OUT_OF_MEMORY. On failure
 * *out is NULL and `err` (optional) receives a NUL-terminated diagnostic,
 * truncated to `err_cap`. */
LU_CORE_API int lu_regex_compile(lu_view pattern, const lu_regex_limits *limits,
                                 lu_regex **out, char *err, size_t err_cap);

/* Release a compiled regex. NULL-safe. */
LU_CORE_API void lu_regex_destroy(lu_regex *re);

/* Number of capture groups, excluding the implicit group 0. */
LU_CORE_API size_t lu_regex_group_count(const lu_regex *re);

/* First (leftmost) match at or after byte offset `start`.
 * Returns 1 on match, 0 on no match, or a negative lu_status:
 *   LU_ERR_LIMIT        text longer than limits.max_input
 *   LU_ERR_OUT_OF_MEMORY, LU_ERR_INVALID_ARG (NULL regex / start > len).
 * `spans` (optional) receives min(span_cap, group_count + 1) entries, group 0
 * (the whole match) first; it is untouched unless the call returns 1. */
LU_CORE_API int lu_regex_search(const lu_regex *re, lu_view text, size_t start,
                                lu_regex_span *spans, size_t span_cap);

/* The whole text must match. Same return convention as lu_regex_search. */
LU_CORE_API int lu_regex_full_match(const lu_regex *re, lu_view text,
                                    lu_regex_span *spans, size_t span_cap);

#ifdef __cplusplus
}
#endif

#endif /* LIGHTUSD_C_SIMPLE_REGEX_H_ */
