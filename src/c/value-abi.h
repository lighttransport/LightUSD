/* SPDX-License-Identifier: Apache-2.0
 * Copyright 2024-Present Light Transport Entertainment Inc.
 *
 * Shared C11 value layout, views, status and type metadata.
 */
#ifndef LIGHTUSD_VALUE_ABI_H_
#define LIGHTUSD_VALUE_ABI_H_

#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#include <cstddef>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Maximally aligned scalar. MSVC declares max_align_t only as std::max_align_t
 * in C++ and not at all in C (even in C11 mode). Its C++ max_align_t is double,
 * which the C union matches in size and alignment, so C and C++ translation
 * units agree on lu_value's layout. */
#if defined(__cplusplus)
typedef std::max_align_t lu_max_align_t;
#elif defined(_MSC_VER)
typedef union lu_max_align_t {
    long long ll;
    long double ld;
    double d;
    void* p;
} lu_max_align_t;
#else
typedef max_align_t lu_max_align_t;
#endif

#ifndef LU_CORE_API
#if defined(_WIN32) && defined(LU_CORE_BUILD_SHARED)
#define LU_CORE_API __declspec(dllexport)
#elif defined(_WIN32) && defined(LU_CORE_USE_SHARED)
#define LU_CORE_API __declspec(dllimport)
#elif defined(__GNUC__) || defined(__clang__)
#define LU_CORE_API __attribute__((visibility("default")))
#else
#define LU_CORE_API
#endif
#endif

#define LU_CORE_C_VERSION_MAJOR 2
#define LU_CORE_C_VERSION_MINOR 0
#define LU_CORE_C_VERSION_PATCH 0

/* ============================================================
 * Status codes
 * ============================================================ */

typedef enum lu_status {
  LU_OK = 0,
  LU_ERR_INVALID_ARG = -1,    /* NULL / out-of-range argument */
  LU_ERR_OUT_OF_MEMORY = -2,  /* allocation failure */
  LU_ERR_LIMIT = -3,          /* structural limit exceeded (see below) */
  LU_ERR_BUFFER = -4,        /* out buffer too small; *out_len = needed size */
  LU_ERR_NOT_FOUND = -6,     /* no such schema/property/shader/rule */
  LU_ERR_INTERNAL = -99
} lu_status;

/* ============================================================
 * Counted byte view
 * ============================================================ */

typedef struct lu_view {
  const char *data;
  size_t len;
} lu_view;

/* View over a NUL-terminated string (uses strlen; returns an empty view for
 * NULL). Not part of the hot path. */
LU_CORE_API lu_view lu_view_from_cstr(const char *s);

/* ============================================================
 * Built-in USD type metadata (src/c/type-names.c)
 *
 * The USD<->TypeId mapping and per-type layout. Metadata only: no per-type
 * executable callbacks. C++ TypeInfo descriptors are constructed field by
 * field from these records; they do not alias the C storage.
 * ============================================================ */

/* TypeId values; keep in sync with ::lightusd::TypeId (type-id.hh). */
typedef enum lu_type_id {
  LU_TYPE_INVALID = 0,
  LU_TYPE_BOOL = 1,
  LU_TYPE_INT = 2,
  LU_TYPE_UINT = 3,
  LU_TYPE_INT64 = 4,
  LU_TYPE_UINT64 = 5,
  LU_TYPE_HALF = 6,
  LU_TYPE_FLOAT = 7,
  LU_TYPE_DOUBLE = 8,
  LU_TYPE_STRING = 9,
  LU_TYPE_TOKEN = 10,
  LU_TYPE_ASSETPATH = 11,
  LU_TYPE_INT2 = 12,
  LU_TYPE_INT3 = 13,
  LU_TYPE_INT4 = 14,
  LU_TYPE_UINT2 = 15,
  LU_TYPE_UINT3 = 16,
  LU_TYPE_UINT4 = 17,
  LU_TYPE_HALF2 = 18,
  LU_TYPE_HALF3 = 19,
  LU_TYPE_HALF4 = 20,
  LU_TYPE_FLOAT2 = 21,
  LU_TYPE_FLOAT3 = 22,
  LU_TYPE_FLOAT4 = 23,
  LU_TYPE_DOUBLE2 = 24,
  LU_TYPE_DOUBLE3 = 25,
  LU_TYPE_DOUBLE4 = 26,
  LU_TYPE_QUATH = 27,
  LU_TYPE_QUATF = 28,
  LU_TYPE_QUATD = 29,
  LU_TYPE_POINT3H = 30,
  LU_TYPE_POINT3F = 31,
  LU_TYPE_POINT3D = 32,
  LU_TYPE_VECTOR3H = 33,
  LU_TYPE_VECTOR3F = 34,
  LU_TYPE_VECTOR3D = 35,
  LU_TYPE_NORMAL3H = 36,
  LU_TYPE_NORMAL3F = 37,
  LU_TYPE_NORMAL3D = 38,
  LU_TYPE_COLOR3H = 39,
  LU_TYPE_COLOR3F = 40,
  LU_TYPE_COLOR3D = 41,
  LU_TYPE_COLOR4H = 42,
  LU_TYPE_COLOR4F = 43,
  LU_TYPE_COLOR4D = 44,
  LU_TYPE_MATRIX2F = 45,
  LU_TYPE_MATRIX2D = 46,
  LU_TYPE_MATRIX3F = 47,
  LU_TYPE_MATRIX3D = 48,
  LU_TYPE_MATRIX4F = 49,
  LU_TYPE_MATRIX4D = 50,
  LU_TYPE_TEXCOORD2H = 51,
  LU_TYPE_TEXCOORD2F = 52,
  LU_TYPE_TEXCOORD2D = 53,
  LU_TYPE_TEXCOORD3H = 54,
  LU_TYPE_TEXCOORD3F = 55,
  LU_TYPE_TEXCOORD3D = 56,
  LU_TYPE_TIMECODE = 57,
  LU_TYPE_EXTENT = 58,
  LU_TYPE_DICTIONARY = 59,
  LU_TYPE_RELATIONSHIP = 60,
  LU_TYPE_REFERENCE = 61,
  LU_TYPE_UCHAR = 62,
  LU_TYPE_FRAME4D = 63,
  LU_TYPE_PATHEXPRESSION = 64,
  LU_TYPE_COUNT = 65,
} lu_type_id;

#define LU_TYPE_FLAG_SCALAR 1
#define LU_TYPE_FLAG_NUMERIC 2


typedef struct lu_type_info {
  uint16_t id;
  const char *name;      /* USD type name, e.g. "float3"; NULL for Invalid */
  const char *cpp_name;  /* C++ spelling; informational */
  size_t size;           /* 0 for variable-size types */
  size_t alignment;
  uint16_t component_type;
  uint8_t component_count;
  uint8_t flags;         /* LU_TYPE_FLAG_* */
} lu_type_info;

/* Row for `id`, or NULL when out of range. */
LU_CORE_API const lu_type_info *lu_type_info_at(uint16_t id);
/* USD type name for `id`, or NULL for Invalid/unknown. */
LU_CORE_API const char *lu_type_name(uint16_t id);
/* TypeId for a bounded type name, or LU_TYPE_INVALID when unknown. */
LU_CORE_API uint16_t lu_type_id_from_name(const char *name, size_t len);
LU_CORE_API size_t lu_type_size(uint16_t id);
LU_CORE_API size_t lu_type_alignment(uint16_t id);
LU_CORE_API int lu_type_is_scalar(uint16_t id);
LU_CORE_API int lu_type_is_numeric(uint16_t id);
LU_CORE_API uint16_t lu_type_component_type(uint16_t id);
LU_CORE_API uint8_t lu_type_component_count(uint16_t id);

/* ============================================================
 * C11 semi-any value core (src/c/value.c)
 *
 * One C11 implementation owns inline values and retained, copy-on-write
 * strings, arrays, dictionaries, boxes and lazy decoder contexts. C++ and
 * language bindings use this carrier without constructing C++ payloads in it.
 * ============================================================ */
#define LU_VALUE_INLINE_CAP 40

typedef enum lu_value_kind {
    LU_VALUE_EMPTY = 0,
    LU_VALUE_BLOCK,
    LU_VALUE_POD,
    LU_VALUE_STRING,
    LU_VALUE_ARRAY,
    LU_VALUE_LAZY_ARRAY,
    LU_VALUE_DICT,
    LU_VALUE_BOX
} lu_value_kind;

typedef struct lu_value {
    uint16_t type;  /* lu_type_id */
    uint8_t kind;   /* lu_value_kind */
    uint8_t flags;
    uint32_t size;  /* array element count where relevant */
    /* 8-byte alignment covers every inline scalar (double / int64 lanes);
     * max_align_t (16 on x86-64) would pad the carrier from 48 to 64 bytes,
     * and composed stages hold tens of millions of values. The layout is
     * reported at run time by lu_abi_get() (value_size / value_alignment). */
    union {
        uint64_t _align;
        double _align_f;
        unsigned char bytes[LU_VALUE_INLINE_CAP];
    } store;
} lu_value;

LU_CORE_API lu_value_kind lu_value_kind_of (uint16_t type);
LU_CORE_API void lu_value_init (lu_value* value, uint16_t type);
LU_CORE_API void lu_value_init_empty (lu_value* value);
LU_CORE_API void lu_value_init_block (lu_value* value);
LU_CORE_API void lu_value_destroy (lu_value* value);
/* Destinations must be initialized. Copies retain C11-owned storage and writes
 * detach shared payloads. Moving between a dictionary and its own child is
 * unsupported; use a separate initialized carrier for that operation. */
LU_CORE_API void lu_value_copy (lu_value* dst, const lu_value* src);
LU_CORE_API void lu_value_move (lu_value* dst, lu_value* src);

#ifdef __cplusplus
}  /* extern "C" */
#endif
#endif /* LIGHTUSD_VALUE_ABI_H_ */
