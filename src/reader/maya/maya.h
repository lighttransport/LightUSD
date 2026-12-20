/* SPDX-License-Identifier: Apache-2.0
 *
 * mayaio: a small, dependency-free (libc only) C11 reader for Autodesk Maya
 * scene files: Maya ASCII (.ma, a MEL command subset) and Maya Binary (.mb,
 * IFF "FOR4"/"FOR8" chunks). See README.md for the supported subset.
 *
 * The reader builds a generic dependency graph: nodes (type, name, DAG
 * parent, attributes as numbers / strings / raw bytes) and connections
 * ("node.attr" -> "node.attr"). It does not evaluate the graph; helpers
 * decode the common pieces (polygon meshes, transforms, unit scale).
 *
 * Every size and offset in the input is checked before use; malformed
 * input fails with an error message and never reads out of bounds.
 */
#ifndef MAYAIO_MAYA_H_
#define MAYAIO_MAYA_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum maya_format {
  MAYA_FORMAT_UNKNOWN = 0,
  MAYA_FORMAT_ASCII = 1,
  MAYA_FORMAT_BINARY = 2
} maya_format;

typedef enum maya_attr_kind {
  MAYA_ATTR_NUMBER = 1, /* num[num_count], `elem` components per element */
  MAYA_ATTR_STRING = 2, /* str (NUL-terminated); multi-part values joined by ' ' */
  MAYA_ATTR_RAW = 3     /* raw[raw_size] (binary MESH / component list chunks) */
} maya_attr_kind;

typedef struct maya_attr {
  /* Attribute path without a trailing index range: ".vt[0:165]" -> "vt",
   * ".uvst[0].uvsp[0:9]" -> "uvst[0].uvsp". No leading '.'. */
  char* name;
  int kind;      /* maya_attr_kind */
  char type[16]; /* -type of the setAttr ("double3", "polyFaces", ...) or the
                    binary chunk tag ("DBL3", "MESH", "CMP#", ...); may be "" */
  double* num;
  size_t num_count;
  size_t elem; /* components per element (1 when unknown) */
  char* str;
  size_t str_len;
  unsigned char* raw;
  size_t raw_size;
} maya_attr;

typedef struct maya_node {
  char* type; /* node type ("transform", "mesh", ...); binary files: from the
                 chunk tag (see maya_binary_type_name), else "tag:XXXX" */
  char* name;
  int32_t parent; /* DAG parent node index, -1 for none */
  maya_attr* attrs;
  size_t attr_count, attr_cap;
  int shared;       /* created with -s (startup/shared node) */
  uint32_t next_same_name; /* internal: name hash chain */
} maya_node;

typedef struct maya_connection {
  char* src; /* "node.attr" as written */
  char* dst;
  int32_t src_node, dst_node; /* resolved node indices, -1 when unresolved */
  const char* src_attr;       /* points into src/dst after the node part ('.' skipped) */
  const char* dst_attr;
} maya_connection;

typedef struct maya_parent_link { /* extra DAG parents (`parent -add`), instancing */
  int32_t child, parent;
} maya_parent_link;

typedef struct maya_scene {
  int format; /* maya_format */
  char version[32];
  char linear_unit[16]; /* "cm" (default), "mm", "m", "in", "ft", ... */
  char angle_unit[16];  /* "deg" or "rad" (binary files store radians) */
  char up_axis[4];      /* "y" (default) or "z" */
  maya_node* nodes;
  size_t node_count, node_cap;
  maya_connection* connections;
  size_t connection_count, connection_cap;
  maya_parent_link* extra_parents;
  size_t extra_parent_count, extra_parent_cap;
  /* Free-form warnings ('\n'-separated), e.g. skipped references. */
  char* warnings;
  size_t warnings_len;
  /* internal */
  void* priv;
} maya_scene;

typedef struct maya_options {
  size_t max_memory; /* bound on bytes allocated for the scene; 0 = unlimited */
  size_t max_nodes;  /* 0 = unlimited */
} maya_options;

/* Detect the format from the first bytes (>= 16 recommended). */
maya_format maya_detect(const void* data, size_t size);

/* Parse a .ma or .mb file held in memory. Returns NULL on failure with a
 * message in err (when errlen > 0). Free with maya_scene_free. */
maya_scene* maya_load_memory(const void* data, size_t size, const maya_options* options, char* err,
                             size_t errlen);
void maya_scene_free(maya_scene* scene);

/* Bytes currently allocated for the scene. */
size_t maya_scene_memory(const maya_scene* scene);

/* Node lookup by name or DAG path ("a|b|c" suffix match, "|a|b" absolute).
 * Returns the first match, -1 when none. */
int32_t maya_find_node(const maya_scene* scene, const char* name_or_path);
/* Attribute lookup (exact name after range stripping). */
const maya_attr* maya_node_attr(const maya_node* node, const char* name);
/* Convenience: the first number of attribute `name`, or `fallback`. */
double maya_attr_number(const maya_node* node, const char* name, double fallback);
/* Copy up to n numbers of `name` into out; returns how many were copied
 * (0 when missing; `out` is left untouched for the missing tail). */
size_t maya_attr_numbers(const maya_node* node, const char* name, double* out, size_t n);
const char* maya_attr_string(const maya_node* node, const char* name);

/* Meters per scene unit for linear_unit (0.01 for cm). */
double maya_meters_per_unit(const maya_scene* scene);
/* Multiply angle attribute values by this to get degrees. */
double maya_degrees_per_angle_unit(const maya_scene* scene);

/* The local transform of a "transform"/"joint" node as a row-vector 4x4
 * matrix (p' = p * M, translation in m[12..14]), composed as Maya does:
 * SP^-1 * S * SH * SP * ST * RP^-1 * RA * R * RP * RT * T (joints: * JO). */
void maya_transform_matrix(const maya_scene* scene, const maya_node* node, double m[16]);

/* Full DAG path of a node ("|a|b|c") into buf; returns the length needed. */
size_t maya_node_path(const maya_scene* scene, int32_t node, char* buf, size_t buflen);

/* ---- polygon meshes ---------------------------------------------------- */

typedef struct maya_uv_set {
  char* name;
  float* uvs; /* 2 * uv_count */
  size_t uv_count;
  int32_t* indices; /* per face-vertex (face_vertex_count), -1 = none */
} maya_uv_set;

typedef struct maya_mesh {
  float* points; /* 3 * point_count (tweaks applied) */
  size_t point_count;
  int32_t* face_counts; /* face_count */
  size_t face_count;
  int32_t* face_indices; /* face_vertex_count */
  size_t face_vertex_count;
  maya_uv_set* uv_sets;
  size_t uv_set_count;
  /* Edge creases (subdivision): vertex pairs + values (Maya crease level). */
  int32_t* crease_edges; /* 2 * crease_count */
  float* crease_values;  /* crease_count */
  size_t crease_count;
  /* Vertex creases. */
  int32_t* corner_vertices;
  float* corner_values;
  size_t corner_count;
  int smooth_preview; /* displaySmoothMesh (".dsm") 1/2: smooth mesh preview on */
  int smooth_level;   /* smoothLevel (".lev"), default 2 */
  int holes_dropped;  /* face holes are not represented; count dropped */
} maya_mesh;

/* Decode a "mesh" node (ASCII vt/ed/fc/uvst/pt/cd, or the binary MESH chunk).
 * Returns 0 on success; on failure err holds a message. A mesh without
 * stored geometry (construction history only) fails with "no geometry". */
int maya_mesh_decode(const maya_scene* scene, const maya_node* node, maya_mesh* out, char* err,
                     size_t errlen);
void maya_mesh_free(maya_mesh* mesh);

/* Parse a component list ("f[0:5] f[9]" ASCII, or a binary CMP# payload)
 * of kind `kind` ('f' faces, 'e' edges, 'v' vertices) into inclusive index
 * ranges appended to *ranges (pairs). Returns the number of pairs, or -1
 * on allocation failure. Free *ranges with free(). */
long maya_component_ranges(const maya_attr* attr, char kind, int32_t** ranges);

/* Binary node-type tag to type name ("XFRM" -> "transform"), NULL if unknown. */
const char* maya_binary_type_name(uint32_t tag);

#ifdef __cplusplus
}
#endif
#endif /* MAYAIO_MAYA_H_ */
