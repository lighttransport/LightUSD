/* SPDX-License-Identifier: Apache-2.0 */
/* Internal helpers shared by the mayaio parsers (not part of the API). */
#ifndef MAYAIO_MAYA_INTERNAL_H_
#define MAYAIO_MAYA_INTERNAL_H_

#include "maya.h"

typedef struct mx_ctx {
  maya_scene* scene;
  char* err;
  size_t errlen;
  int failed;
} mx_ctx;

/* Accounted allocation (charged to options.max_memory). NULL on failure,
 * with an error recorded in ctx. */
void* mx_alloc(mx_ctx* c, size_t n);
void* mx_realloc(mx_ctx* c, void* p, size_t n);
void mx_free(maya_scene* s, void* p);
char* mx_strndup(mx_ctx* c, const char* s, size_t n);
int mx_fail(mx_ctx* c, const char* fmt, ...);
void mx_warn(mx_ctx* c, const char* fmt, ...);

/* Grow an accounted array so it can hold `need` elements of `size` bytes. */
int mx_reserve(mx_ctx* c, void** arr, size_t* cap, size_t need, size_t size);

/* Nodes. Returns the new index or -1. */
int32_t mx_add_node(mx_ctx* c, const char* type, size_t type_len, const char* name, size_t name_len,
                    int32_t parent);
int32_t mx_find(const maya_scene* s, const char* name, size_t len);

/* Attribute storage. `full` is the attribute as written (leading '.'
 * stripped), possibly with a trailing [a] / [a:b] index range. */
maya_attr* mx_attr_slot(mx_ctx* c, maya_node* n, const char* name, size_t len);
int mx_set_numbers(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
                   const double* v, size_t count);
int mx_set_string(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
                  const char* str, size_t len, int append);
int mx_set_raw(mx_ctx* c, maya_node* n, const char* full, size_t full_len, const char* type,
               const unsigned char* raw, size_t len);

int mx_add_connection(mx_ctx* c, const char* src, size_t src_len, const char* dst, size_t dst_len);
int mx_add_parent_link(mx_ctx* c, int32_t child, int32_t parent);
void mx_resolve_connections(maya_scene* s);

maya_scene* mx_scene_new(const maya_options* o);

int mx_parse_ascii(mx_ctx* c, const char* data, size_t size);
int mx_parse_binary(mx_ctx* c, const unsigned char* data, size_t size);

#endif
