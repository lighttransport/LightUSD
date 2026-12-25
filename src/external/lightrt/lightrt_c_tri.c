/*
 * lightrt_c_tri.c - C11 triangle-native fp32 wide BVH (implementation).
 *
 * Pipeline:
 *   1. Precompute per-triangle AABBs + centroids (one pass, arena allocated).
 *   2. Build a binary BVH with binned SAH (16 bins, all three axes accumulated
 *      in a single pass over the primitives of each node).
 *   3. Collapse the binary tree into a wide BVH (4- or 8-ary) with SoA child
 *      bounds, emitted in DFS order. Leaf triangles are swizzled into 4-wide
 *      SoA blocks (lrt_tri4) with precomputed edges; the prim-index
 *      indirection of the binary tree dies here.
 *
 * Traversal: one ray vs all children of a wide node per step (scalar, SSE4 for
 * BVH4, AVX2 for BVH8), ordered stack with deferred tnear culling, 4-wide SoA
 * Moller-Trumbore per leaf block.
 *
 * The slab test uses (bound - org) * invd with infinite invd components
 * replaced by +/-FLT_MAX at ray setup, which cannot produce NaN (0 * FLT_MAX
 * is 0), so the SIMD min/max slab needs no NaN handling.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1 /* madvise + MADV_HUGEPAGE despite _POSIX_C_SOURCE */
#endif

#include "lightrt_c_tri.h"
#include "lrt_sqrtf.h"

/* No floating-point contraction in this file, whatever the build flags. The
 * scalar watertight Woop test (tri_woop_one) and the BITEXACT scalar/SIMD
 * parity rely on every multiply and add rounding separately. Clang fuses
 * a*b-c*d into FMA by default when FMA is enabled (-mfma, -march=native),
 * which breaks watertightness: lrt_tri_intersect_n missed rays on edges
 * shared by two triangles. GCC contracts only in GNU modes. */
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

#include <float.h>
#include <math.h>
/* Route every scalar sqrtf through the ISA's correctly-rounded sqrt
 * instruction (see lrt_sqrtf.h).  Bit-identical to libm sqrtf on all
 * supported targets; the formal c2lean translator maps lrt_sqrtf to the
 * MiniC `sqrt` operation. */
#define sqrtf lrt_sqrtf
#include <stdio.h> /* serialization (fopen/fread/fwrite) */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define LRT_TRI_HAS_MMAP 1
#else
#define LRT_TRI_HAS_MMAP 0
#endif

#if defined(_WIN32)
#include <malloc.h> /* _aligned_malloc / _aligned_free */
#endif

/* C11 <threads.h> is optional in practice: some toolchains (notably llvm-mingw)
 * do not ship the header even though they leave __STDC_NO_THREADS__ undefined.
 * Gate the parallel build/traversal paths on the header actually being present;
 * otherwise fall back to the serial path (functionally identical, slower). */
#if !defined(__STDC_NO_THREADS__) && \
    (!defined(__has_include) || __has_include(<threads.h>))
#define LRT_TRI_HAS_THREADS 1
#else
#define LRT_TRI_HAS_THREADS 0
#endif

/* Count-leading/trailing-zeros: GCC/Clang have __builtin_clzll/__builtin_ctz;
 * MSVC exposes the equivalents via <intrin.h> bit-scan intrinsics. Both the
 * builtins and the intrinsics are undefined for a zero input, so behaviour
 * parity is preserved (call sites never pass zero). */
#if defined(_MSC_VER)
#include <intrin.h>
static inline int lrt_clzll(unsigned long long x) {
    unsigned long idx;
#if defined(_M_X64) || defined(_M_ARM64) || defined(_M_AMD64)
    _BitScanReverse64(&idx, x);
    return 63 - (int)idx;
#else
    /* 32-bit MSVC (x86/ARM) has no _BitScanReverse64: scan the halves. */
    if (_BitScanReverse(&idx, (unsigned long)(x >> 32))) return 31 - (int)idx;
    _BitScanReverse(&idx, (unsigned long)x);
    return 63 - (int)idx;
#endif
}
static inline int lrt_ctz(unsigned int x) {
    unsigned long idx;
    _BitScanForward(&idx, x);
    return (int)idx;
}
#else
static inline int lrt_clzll(unsigned long long x) { return __builtin_clzll(x); }
static inline int lrt_ctz(unsigned int x) { return __builtin_ctz(x); }
#endif

/* ------------------------------------------------------------------------- */
/* SIMD detection (compile-time; scalar fallback always available).          */
/* ------------------------------------------------------------------------- */
#if defined(__AVX2__) && defined(__FMA__)
#define LRT_TRI_HAS_AVX2 1
#else
#define LRT_TRI_HAS_AVX2 0
#endif
#if defined(__SSE4_1__) || LRT_TRI_HAS_AVX2
#define LRT_TRI_HAS_SSE4 1
#else
#define LRT_TRI_HAS_SSE4 0
#endif

#if LRT_TRI_HAS_SSE4
#include <immintrin.h>
#endif

/* ARM A64FX: NEON (128-bit, BVH4) mirrors the SSE4 path; SVE (A64FX = 512-bit,
 * BVH8) mirrors the AVX2 path. Compile-time only, like SSE4/AVX2; the scalar
 * fallback stays available. Build with fcc -Nclang -march=armv8.2-a+sve (the
 * ACLE intrinsics need clang mode).
 *
 * Define LRT_TRI_FORCE_SCALAR to disable every SIMD path (scalar-only) — used
 * to measure the NEON/SVE speedup against the same build's scalar kernel. */
#ifdef LRT_TRI_FORCE_SCALAR
#undef LRT_TRI_HAS_AVX2
#undef LRT_TRI_HAS_SSE4
#define LRT_TRI_HAS_AVX2 0
#define LRT_TRI_HAS_SSE4 0
#define LRT_TRI_HAS_NEON 0
#define LRT_TRI_HAS_SVE 0
#define LRT_TRI_NEON_SHIM 0
#else
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#define LRT_TRI_HAS_NEON 1
#include <arm_neon.h>
#else
#define LRT_TRI_HAS_NEON 0
#endif
#if defined(__ARM_FEATURE_SVE)
#define LRT_TRI_HAS_SVE 1
#include <arm_sve.h>
#else
#define LRT_TRI_HAS_SVE 0
#endif
/* On ARM NEON (no x86 SSE), run the kernel's 4-wide SSE BVH4 code through a
 * minimal SSE->NEON shim: set LRT_TRI_HAS_SSE4 = 1 so all the SSE-written
 * leaf/node/traversal code (triangle, curve, point, sphere, quad, bilinear,
 * qtri, and the parametric-patch traversal drivers) compiles + runs as NEON
 * 4-wide. SVE (BVH8 + fp64) is a separate, native path keyed on
 * LRT_TRI_HAS_SVE. LRT_TRI_NEON_SHIM marks this mode (e.g. for kernel names). */
#if LRT_TRI_HAS_NEON && !LRT_TRI_HAS_SSE4
#define LRT_TRI_NEON_SHIM 1
#if defined(LRT_TRI_SLAB_ROBUST) || defined(LRT_TRI_BITEXACT)
#define LRT_SSE2NEON_EXACT_MINMAX 1 /* x86 a<b?a:b NaN semantics */
#endif
#include "lightrt_sse2neon_min.h"
#undef LRT_TRI_HAS_SSE4
#define LRT_TRI_HAS_SSE4 1
#else
#define LRT_TRI_NEON_SHIM 0
#endif
#endif /* LRT_TRI_FORCE_SCALAR */


/* ---- Conservative primitive-box arithmetic (LRT_TRI_LEAF_BOX_EXACT) -------
 * A box bound computed as fl(c - r), fl(c + r) or fl(x / w) can round INWARD
 * and miss the stored primitive by up to 1/2 ulp (more for x*fl(1/w)); found
 * by formal/tools/primboxcheck.c. Under LEAF_BOX_EXACT (default) these return
 * floats that bracket the exact value; the hull theorems of
 * formal/LightRT/Geom/Hull.lean then give containment of the stored curve /
 * patch / point. TwoSum needs no FMA contraction or fast-math. */
#ifdef LRT_TRI_LEAF_BOX_EXACT
/* Floats bracketing the EXACT sum a + b (TwoSum error term). The leaf
 * intersector tests the triangle v0 + u*e1 + v*e2 with the STORED, rounded
 * edges, so its corners v0 + e are generally not floats (formal/CheckBVH.lean). */
/* Inline next float toward -inf / +inf (nextafterf is an out-of-line libm call;
 * this runs for every rounded box bound). Finite inputs; inf/NaN pass through. */
static inline float tri_next_down(float x) {
    uint32_t u;
    memcpy(&u, &x, 4);
    if ((u & 0x7f800000u) == 0x7f800000u) return x;      /* inf / NaN */
    if ((u & 0x7fffffffu) == 0) u = 0x80000001u;          /* +-0 -> -min subnormal */
    else if (u & 0x80000000u) u++;                        /* negative: away from 0 */
    else u--;                                             /* positive: toward 0 */
    memcpy(&x, &u, 4);
    return x;
}
static inline float tri_next_up(float x) { return -tri_next_down(-x); }
static inline void tri_sum_bracket(float a, float b, float *lo, float *hi) {
    /* plain floats suffice: without -ffast-math the compiler may not
     * reassociate, and there is no product to contract */
    float s = a + b;
    float bb = s - a;
    float err = (a - (s - bb)) + (b - bb);
    *lo = err < 0.0f ? tri_next_down(s) : s;
    *hi = err > 0.0f ? tri_next_up(s) : s;
}
static inline float tri_box_sub(float c, float r) {
    float lo, hi;
    tri_sum_bracket(c, -r, &lo, &hi);
    return lo;
}
static inline float tri_box_add(float c, float r) {
    float lo, hi;
    tri_sum_bracket(c, r, &lo, &hi);
    return hi;
}
/* x / w for w > 0: q*w is exact in double (24+24 bits), so the comparison
 * with x decides the rounding direction exactly. */
static inline float tri_box_div_lo(float x, float w) {
    float q = x / w;
    return ((double)q * (double)w > (double)x) ? tri_next_down(q) : q;
}
static inline float tri_box_div_hi(float x, float w) {
    float q = x / w;
    return ((double)q * (double)w < (double)x) ? tri_next_up(q) : q;
}
#else
static inline float tri_box_sub(float c, float r) { return c - r; }
static inline float tri_box_add(float c, float r) { return c + r; }
static inline float tri_box_div_lo(float x, float w) { return x / w; }
static inline float tri_box_div_hi(float x, float w) { return x / w; }
#endif

/* Portable T0 prefetch (x86 _mm_prefetch vs the GCC/clang builtin on ARM). */
#if LRT_TRI_HAS_SSE4
#define TRI_PREFETCH_T0(p) _mm_prefetch((const char *)(p), _MM_HINT_T0)
#else
#define TRI_PREFETCH_T0(p) __builtin_prefetch((const void *)(p), 0, 3)
#endif

/* Tag for the 4-wide BVH4 SIMD path in kernel_name strings: "neon" when the
 * SSE-written leaves run through the ARM shim, else "sse4". Used only inside
 * #if LRT_TRI_HAS_SSE4 branches (the scalar case keeps its own "scalar"). */
#if LRT_TRI_NEON_SHIM
#define LRT_SIMD4_SUFFIX "neon"
#else
#define LRT_SIMD4_SUFFIX "sse4"
#endif

/* SVE 16-lane Bernstein evaluation of the bicubic Bézier / NURBS patch Newton
 * leaf. Implemented and measured on A64FX, but it is NEUTRAL-to-slightly-slower
 * than the scalar eval (the 9-12 horizontal svaddv reductions per eval cost
 * about as much as the 18 scalar 1D cubic evals, and the eval is not the
 * dominant cost — adaptive subdivision + AABB cull + Newton control flow are).
 * So it is OFF by default; build with -DLRT_TRI_SVE_PATCH_EVAL to use it. */
#if LRT_TRI_HAS_SVE && defined(LRT_TRI_SVE_PATCH_EVAL)
#define LRT_TRI_PATCH_EVAL_SVE 1
#else
#define LRT_TRI_PATCH_EVAL_SVE 0
#endif

/* SVE 16-ray coherent packet for lrt_tri_intersect1N(COHERENT). A big win on
 * primary/coherent rays (~3.9x BVH4), but its results are not bit-identical to
 * the single-ray kernel (different FMA + traversal order -> ULP-level t and
 * tie-break prim_id differences; still matches the fp64 oracle within
 * tolerance). The default intersect1N keeps the bit-exact Ray4 path so
 * batch==single holds; build with -DLRT_TRI_SVE_PACKET to use the fast packet. */
#if LRT_TRI_HAS_SVE && defined(LRT_TRI_SVE_PACKET)
#define LRT_TRI_PACKET_SVE 1
#else
#define LRT_TRI_PACKET_SVE 0
#endif

/* ------------------------------------------------------------------------- */
/* Tunables.                                                                 */
/* ------------------------------------------------------------------------- */
#define TRI_NUM_BINS 16u
#define TRI_DEFAULT_LEAF 60u
#define TRI_MAX_LEAF 60u /* hard cap from the leaf-ref encoding (15 blocks) */
#define TRI_TRAV_COST 1.0f
#define TRI_ISECT_COST 1.0f
#define TRI_MAX_DEPTH 96u
#define TRI_MEDIAN_DEPTH 48u /* force median splits beyond this depth */
#define TRI_ISECT_DET_EPS_SCALE 1e-8f
#define TRI_ISECT_DET_EPS_MIN 1e-12f
#define TRI_ISECT_DET_EPS_MAX 1e-6f
/* Both builders split evenly by count past TRI_MAX_DEPTH, so binary depth is
 * at most TRI_MAX_DEPTH + log2(prims) <= 128. A wide node with k children
 * spans at least log2(k) binary levels and leaves at most k-1 entries on the
 * stack, so a traversal needs at most (128/3)*7 = 299 (BVH8) or
 * (128/4)*15 = 480 (BVH16) entries. */
#define TRI_STACK_SIZE 1024
#define TRI_INF_F 3.402823466e+38f

/* Child reference: bit31 = leaf. Inner: bits30..0 = wide-node index.
 * Leaf: bits30..4 = first lrt_tri4 block index, bits3..0 = block count. */
#define TRI_REF_LEAF_BIT 0x80000000u
#define TRI_REF_IS_LEAF(r) (((r) & TRI_REF_LEAF_BIT) != 0u)
#define TRI_REF_NODE(r) ((r) & 0x7FFFFFFFu)
#define TRI_REF_BLOCK(r) (((r) & 0x7FFFFFFFu) >> 4)
#define TRI_REF_NBLOCKS(r) ((r) & 0xFu)
#define TRI_MAKE_LEAF_REF(block, nblocks) \
    (TRI_REF_LEAF_BIT | ((uint32_t)(block) << 4) | (uint32_t)(nblocks))
#define TRI_MAKE_NODE_REF(idx) ((uint32_t)(idx))

/* ------------------------------------------------------------------------- */
/* Data structures.                                                          */
/* ------------------------------------------------------------------------- */

/* 4-wide node: SoA child bounds, 128 bytes = 2 cache lines.
 * perm[octant] packs an approximate front-to-back slot order (2 bits per
 * position, nearest first) for rays whose direction-sign octant is `octant`;
 * traversal iterates it instead of sorting child tnear values per node. */
typedef struct lrt_bvh4_node {
    float lo_x[4], lo_y[4], lo_z[4];
    float hi_x[4], hi_y[4], hi_z[4];
    uint32_t child[4]; /* child refs; empty slots: 0 with inverted bounds */
    uint32_t nchildren;
    uint8_t perm[8]; /* perm[octant]: slot at position p = (perm >> 2p) & 3 */
    uint32_t _pad;
} lrt_bvh4_node;

/* 8-wide node: 256 bytes = 4 cache lines. */
typedef struct lrt_bvh8_node {
    float lo_x[8], lo_y[8], lo_z[8];
    float hi_x[8], hi_y[8], hi_z[8];
    uint32_t child[8];
    uint32_t nchildren;
    uint32_t _pad[7];
} lrt_bvh8_node;

/* 16-wide node (A64FX SVE fills all 16 fp32 lanes): SoA child bounds, 512 bytes
 * = 8 cache lines. No perm table (traversal insertion-sorts hits like BVH8). */
typedef struct lrt_bvh16_node {
    float lo_x[16], lo_y[16], lo_z[16];
    float hi_x[16], hi_y[16], hi_z[16];
    uint32_t child[16];
    uint32_t nchildren;
    uint32_t _pad[15];
} lrt_bvh16_node;

/* Quantized 8-wide node: child bounds as 8-bit offsets on a node-local grid
 * (org + q * scale, quantization rounded outward so decoded boxes always
 * contain the true ones). 128 bytes = 2 cache lines. */
typedef struct lrt_bvh8q_node {
    float org[3];
    float scale[3];
    uint32_t nchildren;
    uint8_t qlo_x[8], qlo_y[8], qlo_z[8]; /* empty slots: qlo=255 */
    uint8_t qhi_x[8], qhi_y[8], qhi_z[8]; /* empty slots: qhi=0   */
    uint32_t child[8];
    uint32_t _pad[5];
} lrt_bvh8q_node;

/* 4-bit quantized 8-wide node (96 bytes): child bounds as 4-bit offsets, two
 * children packed per byte (child c -> q*[a][c>>1], (c&1)?high:low nibble).
 * Empty slots: qlo nibble 15, qhi nibble 0 (decode inverted). */
typedef struct lrt_bvh8q4_node {
    float org[3];
    float scale[3];
    uint32_t nchildren;
    uint8_t qlo[3][4]; /* [axis][packed]; 8 nibbles per axis */
    uint8_t qhi[3][4];
    uint32_t child[8];
    uint32_t _pad[3];
} lrt_bvh8q4_node;
_Static_assert(sizeof(lrt_bvh8q4_node) == 96, "lrt_bvh8q4_node");

/* Triangle blocks: SoA with precomputed edges, sized to the traversal SIMD
 * width (4 for BVH4/SSE, 8 for BVH8/AVX2). Both share the same generic float
 * layout - 9 arrays of `width` floats (v0xyz, e1xyz, e2xyz) followed by
 * `width` uint32 prim ids - so scalar code can address either width. Padding
 * lanes carry prim_id = LRT_TRI_NO_HIT and all-zero vertices (zero det ->
 * never hit). lrt_tri4 = 160 bytes, lrt_tri8 = 320 bytes. */
typedef struct lrt_tri4 {
    float v0x[4], v0y[4], v0z[4];
    float e1x[4], e1y[4], e1z[4];
    float e2x[4], e2y[4], e2z[4];
    uint32_t prim_id[4];
} lrt_tri4;

typedef struct lrt_tri8 {
    float v0x[8], v0y[8], v0z[8];
    float e1x[8], e1y[8], e1z[8];
    float e2x[8], e2y[8], e2z[8];
    uint32_t prim_id[8];
} lrt_tri8;

/* 16-wide triangle leaf block (A64FX SVE): 640 bytes. Same generic float
 * layout (9 arrays of `width` floats + `width` prim ids) as lrt_tri4/8. */
typedef struct lrt_tri16 {
    float v0x[16], v0y[16], v0z[16];
    float e1x[16], e1y[16], e1z[16];
    float e2x[16], e2y[16], e2z[16];
    uint32_t prim_id[16];
} lrt_tri16;

/* Capsule (hair sub-segment) leaf block: same 160-byte footprint as lrt_tri4,
 * so curve scenes reuse the triangle block allocator and leaf-ref encoding.
 * u0/u1 map a hit back to the parent segment's [0,1] parameter range.
 * Padding lanes: prim = LRT_TRI_NO_HIT, rad = 0 (never hits). */
typedef struct lrt_crv4 {
    float p0x[4], p0y[4], p0z[4];
    float dx[4], dy[4], dz[4]; /* p1 - p0 */
    float rad[4];
    float u0[4], u1[4];
    uint32_t prim[4];
} lrt_crv4;

/* User-geometry leaf block (160 bytes = tri_block_size(4)): per-lane primitive
 * AABB for a 4-wide SIMD box pretest before the (possibly expensive) callback,
 * plus the original prim id. Padding lanes: prim = LRT_TRI_NO_HIT, box inverted
 * (lo=+INF, hi=-INF) so the slab pretest never selects them. */
typedef struct lrt_user4 {
    float lo_x[4], lo_y[4], lo_z[4];
    float hi_x[4], hi_y[4], hi_z[4];
    uint32_t prim[4];
    uint32_t _pad[12];
} lrt_user4;

/* Analytic sphere leaf block (160 bytes = tri_block_size(4)): center + radius
 * per lane. Padding lanes: r = 0, prim = LRT_TRI_NO_HIT (never hit). */
typedef struct lrt_sph4 {
    float cx[4], cy[4], cz[4], r[4];
    uint32_t prim[4];
    uint32_t _pad[20];
} lrt_sph4;

/* New leaf blocks must match the triangle block stride so they reuse the
 * leaf allocator, the leaf-ref encoding, and tri_block_floats addressing. */
_Static_assert(sizeof(lrt_user4) == 160, "lrt_user4 must equal tri_block_size(4)");
_Static_assert(sizeof(lrt_sph4) == 160, "lrt_sph4 must equal tri_block_size(4)");

/* Round-linear curve leaf block (Embree round_linear_curve port): per lane a
 * tapered cone v0=(p0,r0) -> v1=(p1,r1) tangent to its two end spheres, plus the
 * strand neighbors vL,vR (xyz+radius) used to CSG-clip joints. A neighbor with
 * px == +INF marks a strand endpoint (no neighbor). Unlike the capsule leaf this
 * carries its own (larger) stride and is addressed via block_stride, like the
 * quantized leaves. Padding lanes: prim = LRT_TRI_NO_HIT, r0=r1=0 (never hit). */
typedef struct lrt_rlc4 {
    float p0x[4], p0y[4], p0z[4], r0[4];
    float p1x[4], p1y[4], p1z[4], r1[4];
    float pLx[4], pLy[4], pLz[4], rL[4];
    float pRx[4], pRy[4], pRz[4], rR[4];
    uint32_t prim[4];
} lrt_rlc4;
_Static_assert(sizeof(lrt_rlc4) == 272, "lrt_rlc4");

/* Point leaf block (sphere/disc/oriented-disc/ellipse): center + radii + normal
 * per lane. 160 bytes = tri_block_size(4), so it reuses the default leaf
 * allocator + tri_block_floats addressing. */
typedef struct lrt_point4 {
    float cx[4], cy[4], cz[4], r[4];
    float nx[4], ny[4], nz[4];
    uint32_t prim[4];
    float ry[4];
    float angle[4];
} lrt_point4;
_Static_assert(sizeof(lrt_point4) == 160, "lrt_point4 must equal tri_block_size(4)");

/* Flat (ribbon) linear curve leaf block: a segment v0=(p0,r0) -> v1=(p1,r1)
 * rendered as a ray-facing ribbon quad. Own 144-byte stride (addressed via
 * block_stride like lrt_rlc4). Padding lanes: r0=r1=0, prim = LRT_TRI_NO_HIT. */
typedef struct lrt_flat4 {
    float p0x[4], p0y[4], p0z[4], r0[4];
    float p1x[4], p1y[4], p1z[4], r1[4];
    uint32_t prim[4];
} lrt_flat4;
_Static_assert(sizeof(lrt_flat4) == 144, "lrt_flat4");

/* Round cubic-Bezier curve leaf block: 4 curves, each 4 control points (xyz +
 * radius). Own 272-byte stride (addressed via block_stride). Padding lanes:
 * all radii 0, prim = LRT_TRI_NO_HIT. */
typedef struct lrt_bez4 {
    float b0x[4], b0y[4], b0z[4], b0r[4];
    float b1x[4], b1y[4], b1z[4], b1r[4];
    float b2x[4], b2y[4], b2z[4], b2r[4];
    float b3x[4], b3y[4], b3z[4], b3r[4];
    uint32_t prim[4];
} lrt_bez4;
_Static_assert(sizeof(lrt_bez4) == 272, "lrt_bez4");

/* 4-point leaf block (208 bytes, own stride) shared by planar quads and solid
 * tetrahedra: four vertices v0..v3 per lane. QUAD tests two triangles
 * (v0,v1,v2)+(v0,v2,v3); TETRA tests the four faces of the tetra (v0,v1,v2,v3).
 * Padding lanes: prim = LRT_TRI_NO_HIT (degenerate, never hit). */
typedef struct lrt_quad4 {
    float x0[4], y0[4], z0[4];
    float x1[4], y1[4], z1[4];
    float x2[4], y2[4], z2[4];
    float x3[4], y3[4], z3[4];
    uint32_t prim[4];
} lrt_quad4;
_Static_assert(sizeof(lrt_quad4) == 208, "lrt_quad4");

/* Bicubic Bézier surface patch leaf (784 bytes, own stride): 4 patches/block,
 * SoA. cp[c][lane] holds component c (= point k*3 + axis, k = j*4 + i, i = u
 * index 0..3, j = v index 0..3) of 16 control points. Padding lanes: prim =
 * LRT_TRI_NO_HIT. Used for both plain (TRI_PRIM_BEZPATCH) and rational
 * (TRI_PRIM_RBEZPATCH stores 4-component homogeneous CPs in a wider sibling). */
typedef struct lrt_bezpatch4 {
    float cp[48][4];
    uint32_t prim[4];
} lrt_bezpatch4;
_Static_assert(sizeof(lrt_bezpatch4) == 784, "lrt_bezpatch4");

/* Rational bicubic Bézier patch leaf (NURBS, 1104 bytes, own stride): 4
 * patches/block SoA. cp[c][lane] holds homogeneous component c = point k*4 +
 * axis (axis 0..2 = w*x,w*y,w*z; axis 3 = w) of 16 control points. dom[d][lane]
 * = (umin,umax,vmin,vmax) the patch's span in the original surface (local (u,v)
 * is remapped to that global span on a hit). prim = patch index. */
typedef struct lrt_rbezpatch4 {
    float cp[64][4];
    float dom[4][4];
    uint32_t prim[4];
} lrt_rbezpatch4;
_Static_assert(sizeof(lrt_rbezpatch4) == 1104, "lrt_rbezpatch4");

/* Built-in SDF / implicit leaf block (144 bytes, own stride): per lane a shape
 * type, object-space center, bounding radius (for ray-interval clipping), and up
 * to three shape params. Sphere-traced on CPU and GPU (no host callbacks). */
typedef struct lrt_sdf4 {
    float cx[4], cy[4], cz[4];
    float brad[4];
    uint32_t type[4];
    float p0[4], p1[4], p2[4];
    uint32_t prim[4];
} lrt_sdf4;
_Static_assert(sizeof(lrt_sdf4) == 144, "lrt_sdf4");

/* Quantized triangle leaf blocks (4 tris each; store quantized absolute
 * v0,v1,v2 -> decode -> e1=v1-v0, e2=v2-v0 -> Moller-Trumbore). These have their
 * own (smaller, format-specific) stride; the scene carries block_stride and the
 * qtri kernels address blocks by it instead of tri_block_size(). */
typedef struct lrt_qtri16 { /* 16-bit, scene-global grid. 88 bytes. */
    uint16_t qv0x[4], qv0y[4], qv0z[4];
    uint16_t qv1x[4], qv1y[4], qv1z[4];
    uint16_t qv2x[4], qv2y[4], qv2z[4];
    uint32_t prim_id[4];
} lrt_qtri16;
_Static_assert(sizeof(lrt_qtri16) == 88, "lrt_qtri16");

typedef struct lrt_qtri8 { /* 8-bit (q8 uniform / fp8 E4M3), per-block grid. 80 bytes. */
    float org[3], scale[3];
    uint8_t qv0x[4], qv0y[4], qv0z[4];
    uint8_t qv1x[4], qv1y[4], qv1z[4];
    uint8_t qv2x[4], qv2y[4], qv2z[4];
    uint32_t prim_id[4];
    uint32_t _pad;
} lrt_qtri8;
_Static_assert(sizeof(lrt_qtri8) == 80, "lrt_qtri8");

typedef struct lrt_qtri4 { /* 4-bit E2M1, per-block grid (org=center, scale=halfext). 64 bytes. */
    float org[3], scale[3];
    uint8_t nib[18]; /* 9 coords x 4 nibble-lanes (2 lanes/byte) */
    uint8_t _pad6[6];
    uint32_t prim_id[4];
} lrt_qtri4;
_Static_assert(sizeof(lrt_qtri4) == 64, "lrt_qtri4");

static inline uint32_t lrt_qtri_block_stride(int fmt) {
    switch (fmt) {
        case LRT_QTRI_Q16: return (uint32_t)sizeof(lrt_qtri16);
        case LRT_QTRI_FP4: return (uint32_t)sizeof(lrt_qtri4);
        default: return (uint32_t)sizeof(lrt_qtri8); /* Q8, FP8 */
    }
}

/* Byte-typed block addressing by explicit stride (for quantized leaves). */
static inline void *tri_block_ptr(void *blocks, uint32_t idx, uint32_t stride) {
    return (char *)blocks + (size_t)idx * stride;
}

/* Primitive kind stored in lrt_tri_scene.prim_kind / selected by the builders. */
enum {
    TRI_PRIM_TRI = 0,   /* triangle leaves (lrt_tri4 / lrt_tri8)        */
    TRI_PRIM_CURVE = 1, /* capsule leaves (lrt_crv4); legacy s->curve   */
    TRI_PRIM_USER = 2,  /* user callback leaves (lrt_user4)             */
    TRI_PRIM_SPHERE = 3,/* analytic sphere leaves (lrt_sph4)            */
    TRI_PRIM_QTRI = 4,  /* quantized triangle leaves (lrt_qtri*)        */
    TRI_PRIM_RLCURVE = 5,/* round-linear curve leaves (lrt_rlc4)        */
    TRI_PRIM_POINT = 6, /* point leaves (lrt_point4): sphere/disc/odisc */
    TRI_PRIM_FLATCURVE = 7, /* flat (ribbon) linear curve leaves (lrt_flat4) */
    TRI_PRIM_BEZCURVE = 8, /* round cubic Bezier curve leaves (lrt_bez4) */
    TRI_PRIM_QUAD = 9,  /* planar quad (2-triangle) leaves (lrt_quad4)   */
    TRI_PRIM_TETRA = 10,/* solid tetrahedron (4-face) leaves (lrt_quad4) */
    TRI_PRIM_SDF = 11,  /* built-in implicit/SDF leaves (lrt_sdf4)       */
    TRI_PRIM_BILINEAR = 12, /* bilinear patch leaves (lrt_quad4, exact)  */
    TRI_PRIM_BEZPATCH = 13, /* bicubic Bezier surface leaves (lrt_bezpatch4) */
    TRI_PRIM_RBEZPATCH = 14, /* rational bicubic Bezier (NURBS) leaves    */
    TRI_PRIM_TRIMNURBS = 15, /* trimmed NURBS (rbez leaf + scene trim loops) */
    TRI_PRIM_RIBBON = 16, /* oriented quadratic ribbon leaves (lrt_ribbon4) */
    TRI_PRIM_RFRIBBON = 17, /* ray-facing quadratic ribbon (lrt_rfribbon4) */
    TRI_PRIM_RIBBON3 = 18, /* oriented cubic ribbon leaves (lrt_ribbon3_4) */
    TRI_PRIM_CUBICSPAN = 19, /* round cubic spans, segments made per ray (4 ids) */
    TRI_PRIM_RLSHARED = 20 /* round-linear segments of shared points (4 ids) */
};

/* Built-in SDF shapes (lrt_sdf_shape in the header). Evaluated on-device too;
 * no host callbacks, so SDF scenes serialize and GPU-trace. */
enum {
    TRI_SDF_SPHERE = 0, /* params: radius                                 */
    TRI_SDF_BOX = 1,    /* params: half-extent x,y,z                      */
    TRI_SDF_TORUS = 2   /* params: major R, minor r (axis = y)           */
};

/* Point-primitive kind (lrt_tri_scene.point_type), mirroring Embree's point
 * geometry types. Public values in lrt_tri_point_type (lightrt_c_tri.h). */
enum {
    TRI_POINT_SPHERE = 0,       /* analytic sphere (RTC_GEOMETRY_TYPE_SPHERE_POINT) */
    TRI_POINT_DISC = 1,         /* ray-facing disc (RTC_GEOMETRY_TYPE_DISC_POINT) */
    TRI_POINT_ORIENTED_DISC = 2, /* fixed-normal disc (ORIENTED_DISC_POINT) */
    TRI_POINT_ELLIPSE = 3      /* fixed-normal elliptical disc */
};

/* Build-time sub-segment (after hair subdivision). */
typedef struct tri_subseg {
    float p0[3], p1[3];
    float r, u0, u1;
    uint32_t prim;
} tri_subseg;

/* Build-time round-linear curve segment: endpoints + radii + strand neighbors.
 * pL[0]/pR[0] == +INF marks a strand start/end (no neighbor to clip against). */
typedef struct tri_rlcseg {
    float p0[3], r0;
    float p1[3], r1;
    float pL[3], rL;
    float pR[3], rR;
    uint32_t prim;
} tri_rlcseg;

static const float tri_zero3[3] = {0.0f, 0.0f, 0.0f};
/* Write a vector to one lane of a leaf block's `m`x, `m`y and `m`z arrays. */
#define TRI_SET_LANE3(blk, m, lane, v)  \
    do {                                \
        const float *v3_ = (v);         \
        (blk)->m##x[lane] = v3_[0];     \
        (blk)->m##y[lane] = v3_[1];     \
        (blk)->m##z[lane] = v3_[2];     \
    } while (0)

/* Build-time ruled-ribbon segments. The oriented kinds carry the half-width
 * bitangents w0/w1 at u=0/u=1; the ray-facing kind carries the two radii. */
typedef struct tri_ribseg {
    float p0[3], p1[3], p2[3], w0[3], w1[3];
    uint32_t prim;
} tri_ribseg;

typedef struct tri_rfribseg {
    float p0[3], p1[3], p2[3], r0, r1;
    uint32_t prim;
} tri_rfribseg;

typedef struct tri_rib3seg {
    float p0[3], p1[3], p2[3], p3[3], w0[3], w1[3];
    uint32_t prim;
} tri_rib3seg;

struct lrt_tri_scene {
    int layout;    /* traversal width: 4 or 8 */
    int quantized; /* nodes8q used instead of nodes8 */
    int curve;     /* leaf blocks are lrt_crv4 capsules, not triangles */
    int prim_kind; /* TRI_PRIM_*: discriminates the leaf type / dispatch */
    int point_type; /* TRI_POINT_* (only for prim_kind == TRI_PRIM_POINT) */
    uint32_t root;
    uint32_t original_ntris; /* original triangle count (for refit validation) */
    lrt_bvh4_node *nodes4;
    lrt_bvh8_node *nodes8;
    lrt_bvh8q_node *nodes8q;
    lrt_bvh8q4_node *nodes8q4;
    lrt_bvh16_node *nodes16; /* layout == 16 (A64FX SVE) */
    int qnode; /* node-bound quant: 0=linear8(BVH8Q), 1=fp8(E4M3), 2=q4 */
    uint32_t node_count;
    void *blocks; /* lrt_tri4[] when layout==4, lrt_tri8[] when layout==8 */
    uint32_t block_count;
    /* Optional prim_id -> (block*width + lane) map so callers can recover a
     * triangle's object-space vertices from the swizzled leaves (lrt_tri_get_verts)
     * and drop their own vertex copy. Built only for plain TRI_PRIM_TRI scenes;
     * NULL otherwise. */
    uint32_t *prim2slot;
#ifdef LRT_TRI_WATERTIGHT_TRI
    /* Exact input vertices for the watertight leaf, SoA per leaf block (10*width
     * words: v0x[w] v0y[w] v0z[w] v1x.. v2z, then the w prim ids), read by the
     * SIMD leaves (tri_woop4/8_block) and the scalar lane test alike. Padding
     * lanes are zero with prim id LRT_TRI_NO_HIT. The MT edge format (v0 e1 e2)
     * cannot give these back (fl(v1 - v0) + v0 is not v1), so for BVH4/BVH8
     * scenes the leaf blocks themselves are rewritten to this vertex format and
     * wblk aliases s->blocks ("vertex-format" scenes, tri_vfmt; the edges are
     * recomputed as fl(v1 - v0), bit-identical to what the build stored, by
     * the few readers that need them). BVH16 and mmapped legacy-format files
     * keep a separate wblk next to edge blocks. */
    float *wblk;
#endif
    /* Node boxes are the exact min/max of the exact (vertex-format) leaf
     * vertices (LEAF_BOX_EXACT, not SBVH-clipped, not quantized nodes): the
     * precondition of the pruning EXACT_NEAREST key (ExactPrune.woop_key_le_t). */
    int wbox_exact;
    uint32_t block_stride; /* bytes per leaf block (varies for quantized leaves) */
    lrt_tri_stats stats;
    const char *kernel_name;
    /* Quantized-triangle leaves (prim_kind == TRI_PRIM_QTRI). */
    int qfmt;           /* lrt_qtri_format */
    uint32_t qflags;    /* LRT_QTRI_* */
    float qgrid_org[3]; /* scene-global grid (q16 only) */
    float qgrid_scale[3];
    /* Custom-geometry callbacks (prim_kind == TRI_PRIM_USER, incl. SDF). */
    lrt_user_intersect_cb user_isect;
    lrt_user_occluded_cb user_occ; /* NULL => reuse user_isect */
    void *user_ptr;
    void *owned_user; /* heap table freed by scene_free (e.g. SDF), else NULL */
    /* Trimmed-NURBS trim loops in (u,v) param space (scene owns + frees). */
    uint32_t trim_nloops;
    uint32_t *trim_loop_off; /* nloops+1 prefix offsets into trim_pts */
    float *trim_pts;         /* 2*npts (u,v) polyline points */
    /* Post-hit shading: per-prim_id control data for the parametric SURFACE
     * kinds (scene owns + frees). NULL unless a surface builder populated it
     * (and not restored by deserialize/mmap, which omits this aux data). */
    float *shade_cps;      /* per-prim CPs: 12 bilinear / 48 bezpatch / 64 rbez */
    float *shade_dom;      /* 4/prim (umin,umax,vmin,vmax); NURBS only, else NULL */
    /* Curve/ribbon scenes after lrt_tri_scene_compact_shading: shade_cps is
     * NULL and prim_id p's data is read from its leaf, shade_slot[p] =
     * block * 4 + lane (LRT_TRI_NO_HIT: unused id). */
    uint32_t *shade_slot;
    /* TRI_PRIM_CUBICSPAN: shared control points (xyz radius), the packed first
     * control point + TRI_CUBIC_* flags of each span, the radii at its two ends
     * (NULL: from the control points), and the basis weights of the cubic_n + 1
     * points of a span, 4 per point for each of the three bases. */
    float *cubic_cps;
    /* TRI_PRIM_RLSHARED: strand points (xyz radius), one bit per point set at
     * the first point of a strand, and the strands begun before every 512th
     * point. A leaf id is the index of a segment's first point; segment ids
     * leave out the last point of each strand (tri_shared_prim). */
    float *line_pts;
    uint32_t *line_start;
    uint32_t *line_rank;
    uint32_t line_npts;
    uint32_t *cubic_first;
    float *cubic_rad;
    float *cubic_w;
    uint32_t cubic_n, cubic_npts;
    float cubic_min_r;
    uint32_t shade_nprims; /* number of surface prims (prim_id range) */
    uint8_t shade_stride;  /* floats per prim in shade_cps */
    /* Serialization / mmap ownership (Workstream E). */
    int mem_mapped;   /* 1 => nodes/blocks alias map_base; do not free them */
    void *map_base;
    size_t map_size;
    /* Object-space scene AABB (root bounds), for TLAS + serialization. */
    float root_lo[3], root_hi[3];
};

static inline size_t tri_block_size(int width) {
    return width == 4 ? sizeof(lrt_tri4)
                      : width == 16 ? sizeof(lrt_tri16) : sizeof(lrt_tri8);
}

/* Rebuild per-prim post-hit shade data from leaf blocks (defined below; used by
 * the curve builders, the surface builders, and the deserialize/mmap path). */
static void tri_build_shade_data(lrt_tri_scene *s);

/* Generic view of a block: 9 float arrays then the prim_id array. */
static inline const float *tri_block_floats(const void *blocks, uint32_t idx,
                                            int width) {
    return (const float *)((const char *)blocks +
                           (size_t)idx * tri_block_size(width));
}

/* Leaf blocks hold exact v0 v1 v2 instead of v0 e1 e2 (watertight scenes). */
static inline int tri_vfmt(const lrt_tri_scene *s) {
#ifdef LRT_TRI_WATERTIGHT_TRI
    return s->wblk != NULL && s->wblk == (const float *)s->blocks;
#else
    (void)s;
    return 0;
#endif
}

#ifdef LRT_TRI_WATERTIGHT_TRI
/* Scene has a SIMD watertight leaf for its layout (BVH4 SSE / BVH8 AVX2, not
 * quantized nodes); otherwise the watertight build runs the scalar kernels. */
#if LRT_TRI_HAS_AVX2
#define TRI_WBLK_SIMD(s) ((s)->wblk && !(s)->quantized && ((s)->layout == 4 || (s)->layout == 8))
#elif LRT_TRI_HAS_SSE4
#if LRT_TRI_HAS_SVE
#define TRI_WBLK_SIMD(s) ((s)->wblk && !(s)->quantized && \
                          ((s)->layout == 4 || (s)->layout == 8 || (s)->layout == 16))
#else
#define TRI_WBLK_SIMD(s) ((s)->wblk && !(s)->quantized && (s)->layout == 4)
#endif
#else
#define TRI_WBLK_SIMD(s) 0
#endif
/* (Re)build the exact vertices from prim-ordered src (9 floats per prim id,
 * nsrc prims) and the leaf blocks' prim ids. BVH4/BVH8 heap scenes are
 * converted in place to the vertex format (wblk = blocks); otherwise a
 * separate wblk is allocated. Returns 0 on OOM or an out-of-range prim id. */
static int tri_build_wblk(lrt_tri_scene *s, const float *src, size_t nsrc) {
    if (s->prim_kind != TRI_PRIM_TRI) return 1;
    int w = s->layout;
    int inplace = (w == 4 || w == 8) && !s->mem_mapped;
    for (uint32_t b = 0; b < s->block_count; b++) {
        const uint32_t *ids =
            (const uint32_t *)(tri_block_floats(s->blocks, b, w) + 9 * w);
        for (int l = 0; l < w; l++)
            if (ids[l] != LRT_TRI_NO_HIT && ids[l] >= nsrc) return 0;
    }
    if (inplace) {
        if (s->wblk && s->wblk != (float *)s->blocks) free(s->wblk);
        s->wblk = (float *)s->blocks;
    } else if (!s->wblk || s->wblk == (float *)s->blocks) {
        s->wblk = (float *)malloc((size_t)s->block_count * 10 * (size_t)w * sizeof(float) + 64);
        if (!s->wblk) return 0;
    }
    for (uint32_t b = 0; b < s->block_count; b++) {
        const float *f = tri_block_floats(s->blocks, b, w);
        uint32_t ids[16];
        memcpy(ids, f + 9 * w, (size_t)w * 4);
        float *o = &s->wblk[(size_t)b * 10 * w];
        for (int l = 0; l < w; l++) {
            for (int c = 0; c < 9; c++)
                o[c * w + l] = ids[l] == LRT_TRI_NO_HIT ? 0.0f : src[(size_t)ids[l] * 9 + c];
            memcpy(&o[9 * w + l], &ids[l], 4);
        }
    }
    return 1;
}
/* Exact vertices of prim id `prim`, prim-ordered, from wblk (its first slot);
 * for serialization. Missing prims (not in any leaf) stay zero. */
static void tri_wblk_to_prims(const lrt_tri_scene *s, float *out, size_t nprim) {
    int w = s->layout;
    memset(out, 0, nprim * 9 * sizeof(float));
    for (uint32_t b = 0; b < s->block_count; b++) {
        const float *o = &s->wblk[(size_t)b * 10 * w];
        const uint32_t *ids = (const uint32_t *)(o + 9 * w);
        for (int l = 0; l < w; l++)
            if (ids[l] != LRT_TRI_NO_HIT && ids[l] < nprim)
                for (int c = 0; c < 9; c++) out[(size_t)ids[l] * 9 + c] = o[c * w + l];
    }
}
#endif

/* Build the prim_id -> leaf-slot map for a plain triangle scene, so
 * lrt_tri_get_verts can recover object-space vertices from the swizzled leaves.
 * Cheap O(ntris) pass over the leaf blocks; leaves s->prim2slot NULL on any
 * unsupported layout or OOM (caller then keeps its own vertex copy). */
static void tri_build_prim2slot(lrt_tri_scene *s) {
    if (!s || s->prim_kind != TRI_PRIM_TRI || s->quantized || s->curve) return;
    const int w = s->layout; /* 4 or 8 */
    const uint32_t nt = s->original_ntris;
    if (nt == 0) return;
    uint32_t *p2s = (uint32_t *)malloc((size_t)nt * sizeof(uint32_t));
    if (!p2s) return;
    for (uint32_t i = 0; i < nt; i++) p2s[i] = LRT_TRI_NO_HIT;
    for (uint32_t blk = 0; blk < s->block_count; blk++) {
        const float *f = tri_block_floats(s->blocks, blk, w);
        const uint32_t *ids = (const uint32_t *)(const void *)(f + 9 * (size_t)w);
        for (int lane = 0; lane < w; lane++) {
            const uint32_t prim = ids[lane];
            if (prim < nt) p2s[prim] = blk * (uint32_t)w + (uint32_t)lane;
        }
    }
    s->prim2slot = p2s;
}

int lrt_tri_scene_has_verts(const lrt_tri_scene *s) {
    return (s && s->prim2slot) ? 1 : 0;
}

int lrt_tri_get_verts(const lrt_tri_scene *s, uint32_t prim_id, float v0[3],
                      float v1[3], float v2[3]) {
    if (!s || !s->prim2slot || prim_id >= s->original_ntris) return 0;
    const uint32_t slot = s->prim2slot[prim_id];
    if (slot == LRT_TRI_NO_HIT) return 0;
    const int w = s->layout;
    const uint32_t blk = slot / (uint32_t)w;
    const uint32_t lane = slot % (uint32_t)w;
    const float *f = tri_block_floats(s->blocks, blk, w);
    /* Leaves store v0 and the precomputed edges e1=v1-v0, e2=v2-v0 (see
     * tri_emit_leaf); v0 + e is byte-exact for adjacent mesh coords (Sterbenz). */
    if (tri_vfmt(s)) { /* exact vertices */
        for (int a = 0; a < 3; a++) {
            v0[a] = f[a * w + lane];
            v1[a] = f[(3 + a) * w + lane];
            v2[a] = f[(6 + a) * w + lane];
        }
        return 1;
    }
    const float v0x = f[0 * w + lane], v0y = f[1 * w + lane], v0z = f[2 * w + lane];
    v0[0] = v0x;
    v0[1] = v0y;
    v0[2] = v0z;
    v1[0] = v0x + f[3 * w + lane];
    v1[1] = v0y + f[4 * w + lane];
    v1[2] = v0z + f[5 * w + lane];
    v2[0] = v0x + f[6 * w + lane];
    v2[1] = v0y + f[7 * w + lane];
    v2[2] = v0z + f[8 * w + lane];
    return 1;
}

/* Leaf slot (block*width + lane) for a triangle, or LRT_TRI_NO_HIT. Slots run in
 * BVH leaf-emission order, so a caller can lay per-triangle shading out in slot
 * order for cache-coherent hit-time access (adjacent leaf triangles -> adjacent
 * slots). Same lookup lrt_tri_get_verts does internally. */
uint32_t lrt_tri_get_slot(const lrt_tri_scene *s, uint32_t prim_id) {
    if (!s || !s->prim2slot || prim_id >= s->original_ntris) return LRT_TRI_NO_HIT;
    return s->prim2slot[prim_id];
}

/* Number of leaf slots (block_count * width): the size a slot-indexed array must
 * have. Includes padding lanes (their prim_id is LRT_TRI_NO_HIT). */
uint32_t lrt_tri_slot_count(const lrt_tri_scene *s) {
    if (!s) return 0;
    return s->block_count * (uint32_t)s->layout;
}

/* Binary build node (arena, freed after collapse). */
typedef struct tri_bnode {
    float lo[3], hi[3];
    uint32_t a, b;  /* inner: left/right node indices; leaf: a = index offset */
    uint32_t count; /* 0 = inner, >0 = leaf primitive count */
} tri_bnode;

/* Build context. For parallel builds each worker gets a copy with a private
 * [node_next, node_end) slice of the shared bnodes arena and a disjoint range
 * of the shared indices array, so no synchronization is needed. */
typedef struct tri_build_ctx {
    const float *verts; /* caller soup, 9*ntris (NULL for curve scenes), OR
                         * when vidx != NULL: a unique-vertex array (3*nverts)
                         * gathered through vidx (indexed build, see tri_fetch9). */
    const uint32_t *vidx; /* NULL = flat soup; else 3*ntris vertex indices into
                           * `verts` (3 floats/vertex) for indexed triangle input */
    const tri_subseg *subsegs; /* curve sub-segments (NULL for triangles) */
    const tri_rlcseg *rlcsegs; /* round-linear curve segs (TRI_PRIM_RLCURVE) */
    const tri_ribseg *ribsegs;   /* oriented quadratic ribbons (TRI_PRIM_RIBBON) */
    const tri_rfribseg *rfribsegs; /* ray-facing quad ribbons (TRI_PRIM_RFRIBBON) */
    const tri_rib3seg *rib3segs;  /* oriented cubic ribbons (TRI_PRIM_RIBBON3) */
    size_t ntris;
    float *plo;      /* 3*ntris */
    float *phi;      /* 3*ntris */
    float *cen;      /* 3*ntris; NULL = the middle of plo/phi (tri_cen) */
    uint32_t *indices;
    tri_bnode *bnodes;  /* shared arena */
    uint32_t node_next; /* this worker's allocation cursor */
    uint32_t node_end;  /* end of this worker's slice */
    uint32_t max_leaf;
    uint32_t block_shift; /* log2 of the leaf SIMD width (2 or 3) */
    lrt_tri_quality quality;
    int failed;
    /* intra-node parallelism for the big nodes near the root (serial part of
     * the subtree-parallel build); 0/1 = off */
    unsigned par_threads;
    uint32_t *par_scratch; /* ntris u32 scatter buffer (when par_threads > 1) */
    /* LBVH (LRT_TRI_BUILD_FAST): Morton-sorted keys, (morton30 << 32) | prim,
     * index-aligned with the sorted indices[]. NULL for SAH builds. */
    const uint64_t *lbvh_keys;
    uint32_t lbvh_leaf; /* LBVH leaf size (fixed; no SAH leaf decision) */
    int lbvh_chunked;   /* LBVH leaves are exact Morton-order chunks of lbvh_leaf
                         * prims (triangle scenes): every block is full except
                         * the last leaf, removing leaf padding lanes. */
    /* Alternative leaf sources (NULL for triangle/curve builds). emit_kind
     * selects the tri_emit_leaf branch. */
    const float *user_aabbs; /* 6*nprims: lo.xyz hi.xyz (TRI_PRIM_USER) */
    const float *spheres;    /* 4*nprims: cx cy cz r     (TRI_PRIM_SPHERE) */
    const float *points_xyz; /* 3*nprims centers (TRI_PRIM_POINT) */
    const float *points_r;   /* nprims radii    (TRI_PRIM_POINT) */
    const float *points_ry;  /* nprims minor radii (TRI_POINT_ELLIPSE) */
    const float *points_angle; /* tangent-frame roll (TRI_POINT_ELLIPSE) */
    const float *points_n;   /* 3*nprims normals or NULL (TRI_PRIM_POINT) */
    const float *bez_cps;    /* 16*nseg ORIGINAL Bezier CPs (TRI_PRIM_BEZCURVE) */
    uint32_t bez_split;      /* build-time de Casteljau pieces per cubic (>=1) */
    const float *quads;      /* 12*nprims v0v1v2v3 (TRI_PRIM_QUAD/_TETRA/_BILINEAR) */
    const float *bezpatch_cps; /* 48*nprims (16 xyz CPs) (TRI_PRIM_BEZPATCH) */
    const float *rbez_cps;   /* 64*nprims (16 homog CPs) (TRI_PRIM_RBEZPATCH) */
    const float *rbez_dom;   /* 4*nprims (umin,umax,vmin,vmax) */
    const uint32_t *sdf_types;   /* nprims shape type (TRI_PRIM_SDF) */
    const float *sdf_centers;    /* 3*nprims center (TRI_PRIM_SDF) */
    const float *sdf_params;     /* 3*nprims params (TRI_PRIM_SDF) */
    const float *sdf_brad;       /* nprims bounding radius (TRI_PRIM_SDF) */
    uint32_t block_stride;   /* leaf block stride override (0 = default 160) */
    int emit_kind;           /* TRI_PRIM_* */
} tri_build_ctx;

/* Centroid of primitive p on axis a. */
static inline float tri_cen(const tri_build_ctx *c, uint32_t p, int a) {
    const size_t i = (size_t)p * 3 + (size_t)a;
    return c->cen ? c->cen[i] : 0.5f * (c->plo[i] + c->phi[i]);
}

/* ------------------------------------------------------------------------- */
/* Helpers.                                                                  */
/* ------------------------------------------------------------------------- */

#if defined(__linux__)
#include <sys/mman.h>
#endif

/* Threshold above which allocations are 2MB-aligned and madvised for
 * transparent huge pages. Incoherent rays walk the BVH randomly; with 4KB
 * pages a multi-MB structure overwhelms the dTLB, with 2MB pages it fits. */
#define TRI_HUGE_PAGE_SIZE (2u * 1024u * 1024u)

/* C11 aligned_alloc is only in Bionic from API 28; older Android targets use
 * posix_memalign (available on every API level, released with free() too). */
#if !defined(_WIN32) /* Windows uses _aligned_malloc (no C11 aligned_alloc in MSVC/mingw) */
static void *tri_c11_aligned_alloc(size_t align, size_t size) {
#if defined(__ANDROID__) && defined(__ANDROID_API__) && __ANDROID_API__ < 28
    void *p = NULL;
    return posix_memalign(&p, align, size) == 0 ? p : NULL;
#else
    return aligned_alloc(align, size);
#endif
}
#endif

static void *tri_aligned_alloc(size_t align, size_t size) {
#if defined(__linux__) && defined(MADV_HUGEPAGE) && !defined(LRT_TRI_NO_HUGEPAGE)
    if (size >= TRI_HUGE_PAGE_SIZE) {
        size_t a = TRI_HUGE_PAGE_SIZE;
        size_t sz = (size + a - 1u) & ~(a - 1u);
        void *p = tri_c11_aligned_alloc(a, sz);
        if (p) {
            (void)madvise(p, sz, MADV_HUGEPAGE);
            return p;
        }
        /* fall through to the normal path on failure */
    }
#endif
    size = (size + align - 1u) & ~(align - 1u);
#if defined(_WIN32)
    /* mingw (incl. llvm-mingw UCRT) has no C11 aligned_alloc; use the Win32
     * _aligned_malloc/_aligned_free pair (declared in <malloc.h>). */
    return _aligned_malloc(size, align);
#else
    return tri_c11_aligned_alloc(align, size);
#endif
}

static void tri_aligned_free(void *p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}

static inline float tri_minf(float a, float b) { return a < b ? a : b; }
static inline float tri_maxf(float a, float b) { return a > b ? a : b; }

/* Scalar ray/sphere nearest-hit distance. This is the exact fp32 core of the
 * sphere point primitive (tri_point_isect_one, sphere branch) factored into a
 * translatable helper: it exercises the correctly-rounded sqrt path that the
 * c2lean bridge models as `FP.Binary32.sqrtBits`. Returns -1 on a miss.
 *
 * Kept here as the smallest kernel that makes c2lean's sqrtf support
 * end-to-end testable (Tier 1.2); the main intersectors call sqrtf directly. */
static inline float tri_sphere_dist_f(const float *o, const float *d,
                                      const float *c, float r) {
    float ex = c[0] - o[0], ey = c[1] - o[1], ez = c[2] - o[2];
    float proj = ex * d[0] + ey * d[1] + ez * d[2];
    float l2 = ex * ex + ey * ey + ez * ez;
    float perp2 = l2 - proj * proj;
    float disc = r * r - perp2;
    if (disc < 0.0f) return -1.0f;
    return proj - sqrtf(disc);
}
/* LRT_TRI_EXACT_NEAREST: closest-hit node tests never depend on the current
 * best hit (box test against tmax, children pushed with tnear = tmin), so the
 * tnear-vs-hit-t comparison that can cull a nearer hit at the ulp level never
 * happens (formal: Flat.run_root with C2 trivial, i.e. exactly brute force,
 * given a conservative box test, see LRT_TRI_SLAB_ROBUST / _LEAF_BOX_EXACT).
 * Costs early-out pruning; plain-triangle closest-hit (scalar/SSE/AVX2). */
#ifdef LRT_TRI_EXACT_NEAREST
#define TRI_CULL_T(best, tmax) (tmax)
#define TRI_PUSH_TN(tn, tmin) (tmin)
#else
#define TRI_CULL_T(best, tmax) (best)
#define TRI_PUSH_TN(tn, tmin) (tn)
#endif
#define TRI_SLAB_K 0x1.00000ap+0f /* 1 + 10u: Robust/Slab.lean ize_constant_sufficient */
/* Per-axis slab entry: min(tl, th); under LRT_TRI_SLAB_ROBUST the operands are
 * swapped so a NaN plane (parallel ray on it) is dropped (see tri_slab_scalar). */
#ifdef LRT_TRI_SLAB_ROBUST
#define TRI_SLAB_TN_PS(tl, th) _mm_min_ps(th, tl)
#define TRI_SLAB_TN_PS256(tl, th) _mm256_min_ps(th, tl)
#else
#define TRI_SLAB_TN_PS(tl, th) _mm_min_ps(tl, th)
#define TRI_SLAB_TN_PS256(tl, th) _mm256_min_ps(tl, th)
#endif

static inline float tri_surface_area(const float lo[3], const float hi[3]) {
    float dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    if (dx < 0.0f || dy < 0.0f || dz < 0.0f) return 0.0f;
    return 2.0f * (dx * dy + dy * dz + dz * dx);
}

static inline void tri_box_reset(float lo[3], float hi[3]) {
    lo[0] = lo[1] = lo[2] = TRI_INF_F;
    hi[0] = hi[1] = hi[2] = -TRI_INF_F;
}

static inline void tri_box_expand(float lo[3], float hi[3], const float plo[3],
                                  const float phi[3]) {
    for (int a = 0; a < 3; a++) {
        lo[a] = tri_minf(lo[a], plo[a]);
        hi[a] = tri_maxf(hi[a], phi[a]);
    }
}

static inline int tri_longest_axis(const float lo[3], const float hi[3]) {
    float dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    if (dx > dy && dx > dz) return 0;
    if (dy > dz) return 1;
    return 2;
}

/* Leaves are intersected one SIMD block at a time, so SAH counts blocks of
 * the traversal width, not triangles (Embree's blockSize model). */
static inline float tri_sah_blocks(uint32_t n, uint32_t block_shift) {
    return (float)((n + (1u << block_shift) - 1u) >> block_shift);
}

/* SAH bin (file scope: shared by the serial and parallel binning paths). */
typedef struct tri_bin {
    float lo[3], hi[3];
    uint32_t count;
} tri_bin;

/* ------------------------------------------------------------------------- */
/* Parallel-for helper (C11 threads).                                        */
/* ------------------------------------------------------------------------- */
#if LRT_TRI_HAS_THREADS
#include <threads.h>

#define TRI_PAR_NODE_MIN (1u << 16) /* intra-node parallelism above this */
#define TRI_PAR_MAX_THREADS 32u
/* Binning/partition passes are memory-bound and spawn threads per call;
 * beyond ~8 helpers they cost more than they return (measured on a 16-core
 * Threadripper 1950X: 8 threads beat 16/32 for the intra-node passes). */
#define TRI_PAR_NODE_THREADS 8u

typedef struct tri_pfor_job {
    void (*fn)(void *arg, unsigned chunk, uint32_t begin, uint32_t end);
    void *arg;
    uint32_t n;
    unsigned nchunks;
    atomic_uint next;
} tri_pfor_job;

static int tri_pfor_worker(void *p) {
    tri_pfor_job *job = (tri_pfor_job *)p;
    for (;;) {
        unsigned c =
            atomic_fetch_add_explicit(&job->next, 1u, memory_order_relaxed);
        if (c >= job->nchunks) return 0;
        uint32_t begin = (uint32_t)(((uint64_t)job->n * c) / job->nchunks);
        uint32_t end = (uint32_t)(((uint64_t)job->n * (c + 1u)) / job->nchunks);
        job->fn(job->arg, c, begin, end);
    }
}

/* Run fn over [0,n) split into `threads` contiguous chunks. Chunk boundaries
 * depend only on (n, threads), so results are deterministic. */
static void tri_parallel_for(uint32_t n, unsigned threads,
                             void (*fn)(void *, unsigned, uint32_t, uint32_t),
                             void *arg) {
    if (threads > TRI_PAR_MAX_THREADS) threads = TRI_PAR_MAX_THREADS;
    if (threads < 1) threads = 1;
    tri_pfor_job job = {fn, arg, n, threads, 0};
    atomic_init(&job.next, 0u);
    thrd_t tids[TRI_PAR_MAX_THREADS];
    unsigned spawned = 0;
    for (unsigned i = 0; i + 1 < threads; i++) {
        if (thrd_create(&tids[i], tri_pfor_worker, &job) != thrd_success) break;
        spawned++;
    }
    tri_pfor_worker(&job); /* the calling thread participates */
    for (unsigned i = 0; i < spawned; i++) thrd_join(tids[i], NULL);
}
#endif /* !__STDC_NO_THREADS__ */

/* ------------------------------------------------------------------------- */
/* Binary SAH build.                                                         */
/* ------------------------------------------------------------------------- */

#if LRT_TRI_HAS_THREADS
/* Parallel 3-axis binning over indices[first+begin, first+end) per chunk. */
typedef struct tri_bin_job {
    const tri_build_ctx *c;
    uint32_t first;
    const float *amin;
    const float *ascale;
    const int *axis_ok;
    tri_bin (*bins)[3][TRI_NUM_BINS]; /* one set per chunk */
} tri_bin_job;

static void tri_bin_chunk(void *arg, unsigned chunk, uint32_t begin,
                          uint32_t end) {
    tri_bin_job *j = (tri_bin_job *)arg;
    const tri_build_ctx *c = j->c;
    tri_bin(*bins)[TRI_NUM_BINS] = j->bins[chunk];
    for (int a = 0; a < 3; a++) {
        for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
            tri_box_reset(bins[a][b].lo, bins[a][b].hi);
            bins[a][b].count = 0;
        }
    }
    for (uint32_t i = begin; i < end; i++) {
        uint32_t p = c->indices[j->first + i];
        const float *pl = &c->plo[(size_t)p * 3];
        const float *ph = &c->phi[(size_t)p * 3];
        for (int a = 0; a < 3; a++) {
            if (!j->axis_ok[a]) continue;
            uint32_t b = (uint32_t)((tri_cen(c, p, a) - j->amin[a]) * j->ascale[a]);
            if (b >= TRI_NUM_BINS) b = TRI_NUM_BINS - 1;
            tri_box_expand(bins[a][b].lo, bins[a][b].hi, pl, ph);
            bins[a][b].count++;
        }
    }
}

/* Parallel two-pass partition: count per chunk, prefix-sum, scatter into the
 * scratch buffer, copy back. */
typedef struct tri_part_job {
    tri_build_ctx *c;
    uint32_t first;
    int axis;
    float pos;
    uint32_t nleft[TRI_PAR_MAX_THREADS];
    uint32_t left_off[TRI_PAR_MAX_THREADS];
    uint32_t right_off[TRI_PAR_MAX_THREADS];
    uint32_t mid;
} tri_part_job;

static void tri_part_count(void *arg, unsigned chunk, uint32_t begin,
                           uint32_t end) {
    tri_part_job *j = (tri_part_job *)arg;
    const tri_build_ctx *c = j->c;
    uint32_t nl = 0;
    for (uint32_t i = begin; i < end; i++) {
        uint32_t p = c->indices[j->first + i];
        nl += tri_cen(c, p, j->axis) < j->pos;
    }
    j->nleft[chunk] = nl;
}

static void tri_part_scatter(void *arg, unsigned chunk, uint32_t begin,
                             uint32_t end) {
    tri_part_job *j = (tri_part_job *)arg;
    const tri_build_ctx *c = j->c;
    uint32_t *out = c->par_scratch + j->first;
    uint32_t lo = j->left_off[chunk];
    uint32_t ro = j->mid + j->right_off[chunk];
    for (uint32_t i = begin; i < end; i++) {
        uint32_t p = c->indices[j->first + i];
        if (tri_cen(c, p, j->axis) < j->pos) {
            out[lo++] = p;
        } else {
            out[ro++] = p;
        }
    }
}

static void tri_part_copyback(void *arg, unsigned chunk, uint32_t begin,
                              uint32_t end) {
    tri_part_job *j = (tri_part_job *)arg;
    (void)chunk;
    memcpy(j->c->indices + j->first + begin, j->c->par_scratch + j->first + begin,
           (size_t)(end - begin) * sizeof(uint32_t));
}
#endif /* !__STDC_NO_THREADS__ */

/* Per-triangle AABB + centroid precompute. Returns non-zero on non-finite
 * input. Parallelized by chunks when threads > 1. */
/* Return a pointer to triangle `i`'s 9 object-space floats (v0 v1 v2). For a
 * flat soup (vidx == NULL) this is a zero-copy view into `verts`; for indexed
 * input it gathers the three vertices through vidx into `buf` (byte-identical
 * floats, just relocated from the caller's de-index into the build). */
static inline const float *tri_fetch9(const float *verts, const uint32_t *vidx,
                                      size_t i, float buf[9]) {
    if (!vidx) return &verts[i * 9];
    const uint32_t a = vidx[i * 3 + 0];
    const uint32_t b = vidx[i * 3 + 1];
    const uint32_t c = vidx[i * 3 + 2];
    memcpy(&buf[0], &verts[(size_t)a * 3], 3 * sizeof(float));
    memcpy(&buf[3], &verts[(size_t)b * 3], 3 * sizeof(float));
    memcpy(&buf[6], &verts[(size_t)c * 3], 3 * sizeof(float));
    return buf;
}

typedef struct tri_precompute_job {
    tri_build_ctx *c;
    atomic_int bad;
} tri_precompute_job;

static void tri_precompute_chunk_impl(tri_build_ctx *c, uint32_t begin,
                                      uint32_t end, int *bad_out) {
    int bad = 0;
    for (uint32_t i = begin; i < end; i++) {
        float vbuf[9];
        const float *v = tri_fetch9(c->verts, c->vidx, i, vbuf);
        for (int a = 0; a < 3; a++) {
            /* check the vertices, not min/max results: minf/maxf comparisons
             * are false for NaN and would swallow it */
            if (!isfinite(v[a]) || !isfinite(v[3 + a]) || !isfinite(v[6 + a])) {
                bad = 1;
            }
            float lo = tri_minf(v[a], tri_minf(v[3 + a], v[6 + a]));
            float hi = tri_maxf(v[a], tri_maxf(v[3 + a], v[6 + a]));
            c->plo[(size_t)i * 3 + a] = lo;
            c->phi[(size_t)i * 3 + a] = hi;
            c->cen[(size_t)i * 3 + a] = 0.5f * (lo + hi);
        }
        c->indices[i] = i;
    }
    if (bad) *bad_out = 1;
}

#if LRT_TRI_HAS_THREADS
static void tri_precompute_chunk(void *arg, unsigned chunk, uint32_t begin,
                                 uint32_t end) {
    (void)chunk;
    tri_precompute_job *j = (tri_precompute_job *)arg;
    int bad = 0;
    tri_precompute_chunk_impl(j->c, begin, end, &bad);
    if (bad) atomic_store_explicit(&j->bad, 1, memory_order_relaxed);
}
#endif

static int tri_precompute(tri_build_ctx *c, unsigned threads) {
#if LRT_TRI_HAS_THREADS
    if (threads > 1 && c->ntris >= TRI_PAR_NODE_MIN) {
        tri_precompute_job j;
        j.c = c;
        atomic_init(&j.bad, 0);
        tri_parallel_for((uint32_t)c->ntris, threads, tri_precompute_chunk, &j);
        return atomic_load(&j.bad);
    }
#else
    (void)threads;
#endif
    int bad = 0;
    tri_precompute_chunk_impl(c, 0, (uint32_t)c->ntris, &bad);
    return bad;
}

/* Partition indices[first, first+num) by centroid[axis] < pos; returns the
 * left-side count. Uses the parallel path for large nodes when enabled. */
static uint32_t tri_partition(tri_build_ctx *c, uint32_t first, uint32_t num,
                              int axis, float pos) {
#if LRT_TRI_HAS_THREADS
    if (c->par_threads > 1 && c->par_scratch && num >= TRI_PAR_NODE_MIN) {
        tri_part_job j;
        j.c = c;
        j.first = first;
        j.axis = axis;
        j.pos = pos;
        unsigned threads = c->par_threads;
        if (threads > TRI_PAR_NODE_THREADS) threads = TRI_PAR_NODE_THREADS;
        tri_parallel_for(num, threads, tri_part_count, &j);
        uint32_t mid = 0, racc = 0;
        for (unsigned t = 0; t < threads; t++) mid += j.nleft[t];
        uint32_t lacc = 0;
        for (unsigned t = 0; t < threads; t++) {
            uint32_t begin = (uint32_t)(((uint64_t)num * t) / threads);
            uint32_t end = (uint32_t)(((uint64_t)num * (t + 1u)) / threads);
            j.left_off[t] = lacc;
            j.right_off[t] = racc;
            lacc += j.nleft[t];
            racc += (end - begin) - j.nleft[t];
        }
        j.mid = mid;
        tri_parallel_for(num, threads, tri_part_scatter, &j);
        tri_parallel_for(num, threads, tri_part_copyback, &j);
        return mid;
    }
#endif
    uint32_t mid = 0;
    for (uint32_t i = 0; i < num; i++) {
        uint32_t p = c->indices[first + i];
        if (tri_cen(c, p, axis) < pos) {
            uint32_t tmp = c->indices[first + i];
            c->indices[first + i] = c->indices[first + mid];
            c->indices[first + mid] = tmp;
            mid++;
        }
    }
    return mid;
}

/* Allocate and fill one binary node over indices[first, first+num): computes
 * bounds, makes it a leaf, or picks a split and partitions the range. Returns
 * the node index; *out_mid > 0 iff the node is inner (split position). */
static uint32_t tri_build_node(tri_build_ctx *c, uint32_t first, uint32_t num,
                               uint32_t depth, uint32_t *out_mid) {
    *out_mid = 0;
    if (c->failed) return 0;
    if (c->node_next >= c->node_end) {
        c->failed = 1;
        return 0;
    }

    const float *plo = c->plo;
    const float *phi = c->phi;
    uint32_t *indices = c->indices;

    /* Node bounds + centroid bounds in one pass. */
    float nlo[3], nhi[3], clo[3], chi[3];
    tri_box_reset(nlo, nhi);
    tri_box_reset(clo, chi);
    for (uint32_t i = 0; i < num; i++) {
        uint32_t p = indices[first + i];
        tri_box_expand(nlo, nhi, &plo[(size_t)p * 3], &phi[(size_t)p * 3]);
        for (int a = 0; a < 3; a++) {
            float ce = tri_cen(c, p, a);
            clo[a] = tri_minf(clo[a], ce);
            chi[a] = tri_maxf(chi[a], ce);
        }
    }

    uint32_t node_idx = c->node_next++;
    tri_bnode *node = &c->bnodes[node_idx];
    for (int a = 0; a < 3; a++) {
        node->lo[a] = nlo[a];
        node->hi[a] = nhi[a];
    }

    /* One block (or the user's cap, if tighter) is always a leaf; larger
     * ranges up to max_leaf become leaves only when SAH favors it below. */
    uint32_t block_width = 1u << c->block_shift;
    uint32_t always_leaf = c->max_leaf < block_width ? c->max_leaf : block_width;
    if (num <= always_leaf) {
        node->a = first;
        node->b = 0;
        node->count = num;
        return node_idx;
    }

    int best_axis = -1;
    float best_pos = 0.0f;
    int use_median = (c->quality == LRT_TRI_BUILD_FAST) ||
                     depth >= TRI_MEDIAN_DEPTH;

    if (!use_median) {
        /* Binned SAH: one pass over the primitives bins all three axes. */
        tri_bin bins[3][TRI_NUM_BINS];
        float amin[3], ascale[3];
        int axis_ok[3];
        for (int a = 0; a < 3; a++) {
            amin[a] = clo[a];
            float ext = chi[a] - clo[a];
            axis_ok[a] = ext > 1e-6f;
            ascale[a] = axis_ok[a] ? (float)TRI_NUM_BINS / ext : 0.0f;
            for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                tri_box_reset(bins[a][b].lo, bins[a][b].hi);
                bins[a][b].count = 0;
            }
        }

#if LRT_TRI_HAS_THREADS
        /* One set per build: an application can build scenes concurrently. */
        tri_bin(*chunk_bins)[3][TRI_NUM_BINS] = NULL;
        if (c->par_threads > 1 && num >= TRI_PAR_NODE_MIN)
            chunk_bins = (tri_bin(*)[3][TRI_NUM_BINS])malloc(
                TRI_PAR_NODE_THREADS * sizeof(*chunk_bins));
        if (chunk_bins) {
            unsigned threads = c->par_threads;
            if (threads > TRI_PAR_NODE_THREADS) threads = TRI_PAR_NODE_THREADS;
            tri_bin_job j = {c, first, amin, ascale, axis_ok, chunk_bins};
            tri_parallel_for(num, threads, tri_bin_chunk, &j);
            for (unsigned t = 0; t < threads; t++) {
                for (int a = 0; a < 3; a++) {
                    for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                        tri_box_expand(bins[a][b].lo, bins[a][b].hi,
                                       chunk_bins[t][a][b].lo,
                                       chunk_bins[t][a][b].hi);
                        bins[a][b].count += chunk_bins[t][a][b].count;
                    }
                }
            }
            free(chunk_bins);
        } else
#endif
        {
            for (uint32_t i = 0; i < num; i++) {
                uint32_t p = indices[first + i];
                const float *pl = &plo[(size_t)p * 3];
                const float *ph = &phi[(size_t)p * 3];
                for (int a = 0; a < 3; a++) {
                    if (!axis_ok[a]) continue;
                    uint32_t b = (uint32_t)((tri_cen(c, p, a) - amin[a]) * ascale[a]);
                    if (b >= TRI_NUM_BINS) b = TRI_NUM_BINS - 1;
                    tri_box_expand(bins[a][b].lo, bins[a][b].hi, pl, ph);
                    bins[a][b].count++;
                }
            }
        }

        float parent_area = tri_surface_area(nlo, nhi);
        if (parent_area <= 0.0f) parent_area = 1.0f;
        float best_cost = TRI_INF_F;

        for (int a = 0; a < 3; a++) {
            if (!axis_ok[a]) continue;
            /* Left prefix sweep. */
            float left_area[TRI_NUM_BINS];
            uint32_t left_cnt[TRI_NUM_BINS];
            float run_lo[3], run_hi[3];
            uint32_t run = 0;
            tri_box_reset(run_lo, run_hi);
            for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                tri_box_expand(run_lo, run_hi, bins[a][b].lo, bins[a][b].hi);
                run += bins[a][b].count;
                left_area[b] = tri_surface_area(run_lo, run_hi);
                left_cnt[b] = run;
            }
            /* Right suffix sweep, evaluating each split plane. */
            tri_box_reset(run_lo, run_hi);
            run = 0;
            for (uint32_t b = TRI_NUM_BINS - 1; b > 0; b--) {
                tri_box_expand(run_lo, run_hi, bins[a][b].lo, bins[a][b].hi);
                run += bins[a][b].count;
                uint32_t lc = left_cnt[b - 1];
                if (lc == 0 || run == 0) continue;
                float cost = TRI_TRAV_COST +
                             TRI_ISECT_COST *
                                 (tri_sah_blocks(lc, c->block_shift) *
                                      left_area[b - 1] +
                                  tri_sah_blocks(run, c->block_shift) *
                                      tri_surface_area(run_lo, run_hi)) /
                                 parent_area;
                if (cost < best_cost) {
                    best_cost = cost;
                    best_axis = a;
                    best_pos = amin[a] + (float)b / ascale[a];
                }
            }
        }

        /* If no profitable split exists, prefer a leaf when small enough. */
        float leaf_cost = TRI_ISECT_COST * tri_sah_blocks(num, c->block_shift);
        if (best_axis < 0 || best_cost >= leaf_cost) {
            if (num <= c->max_leaf) {
                node->a = first;
                node->b = 0;
                node->count = num;
                return node_idx;
            }
            use_median = 1; /* must keep splitting; fall back to median */
        }
    }

    uint32_t mid;
    if (use_median || best_axis < 0) {
        /* Object-median split on the longest centroid axis. A centroid-
         * threshold partition at the midpoint approximates the median; exact
         * balance is restored by the num/2 fallback below. */
        int axis = tri_longest_axis(clo, chi);
        mid = tri_partition(c, first, num, axis, 0.5f * (clo[axis] + chi[axis]));
    } else {
        mid = tri_partition(c, first, num, best_axis, best_pos);
    }
    if (mid == 0 || mid == num) mid = num / 2; /* fallback: median by index */

    if (depth + 1 >= TRI_MAX_DEPTH) {
        /* Pathological recursion: clamp into a (possibly oversized) chain of
         * leaves by splitting evenly; depth grows by log2 only. */
        mid = num / 2;
    }

    node->count = 0;
    *out_mid = mid;
    return node_idx;
}

static uint32_t tri_build_recursive(tri_build_ctx *c, uint32_t first,
                                    uint32_t num, uint32_t depth) {
    uint32_t mid;
    uint32_t node_idx = tri_build_node(c, first, num, depth, &mid);
    if (c->failed || mid == 0) return node_idx; /* leaf (or failure) */

    uint32_t left = tri_build_recursive(c, first, mid, depth + 1);
    uint32_t right = tri_build_recursive(c, first + mid, num - mid, depth + 1);
    if (c->failed) return 0;

    tri_bnode *node = &c->bnodes[node_idx];
    node->a = left;
    node->b = right;
    return node_idx;
}

/* ---- LBVH (Morton) fast build ---------------------------------------------
 *
 * LRT_TRI_BUILD_FAST: quantize centroids to 30-bit Morton codes, radix-sort
 * (morton << 32) | prim keys, then build the binary tree by splitting each
 * sorted range at its highest differing Morton bit (binary search - no
 * binning, no partitioning). Bounds are unioned bottom-up. ~O(N) build with
 * SAH quality typically within ~10-20% of the binned builder.
 */

/* Spread the low 10 bits of v so each lands at every 3rd bit position. */
static inline uint32_t tri_morton_expand10(uint32_t v) {
    v &= 0x3FFu;
    v = (v | (v << 16)) & 0x030000FFu;
    v = (v | (v << 8)) & 0x0300F00Fu;
    v = (v | (v << 4)) & 0x030C30C3u;
    v = (v | (v << 2)) & 0x09249249u;
    return v;
}

/* LSD radix sort of n keys by their high-32 Morton bits (bytes 4..7). The
 * low-32 prim id makes keys unique, so the result is fully deterministic.
 * Returns the array holding the sorted keys (keys or tmp). */
static uint64_t *tri_radix_sort_keys(uint64_t *keys, uint64_t *tmp, size_t n) {
    uint64_t *src = keys, *dst = tmp;
    for (int byte = 4; byte < 8; byte++) {
        uint32_t shift = (uint32_t)byte * 8u;
        size_t count[256];
        memset(count, 0, sizeof(count));
        for (size_t i = 0; i < n; i++) count[(src[i] >> shift) & 0xFFu]++;
        /* skip passes where every key shares the digit (e.g. byte 7 has only
         * 6 used bits, and small scenes leave high bytes constant) */
        int trivial = 0;
        for (int d = 0; d < 256; d++) {
            if (count[d] == n) {
                trivial = 1;
                break;
            }
            if (count[d] != 0) break;
        }
        if (trivial) continue;
        size_t offset[256];
        size_t sum = 0;
        for (int d = 0; d < 256; d++) {
            offset[d] = sum;
            sum += count[d];
        }
        for (size_t i = 0; i < n; i++) {
            dst[offset[(src[i] >> shift) & 0xFFu]++] = src[i];
        }
        uint64_t *t = src;
        src = dst;
        dst = t;
    }
    return src;
}

/* First index in (0, num) where the highest differing Morton bit flips, or
 * num/2 when all codes in the range are equal. */
static uint32_t tri_lbvh_find_split(const uint64_t *keys, uint32_t first,
                                    uint32_t num) {
    uint64_t kf = keys[first] >> 32;
    uint64_t kl = keys[first + num - 1] >> 32;
    uint64_t x = kf ^ kl;
    if (x == 0) return num / 2; /* identical codes: median */
    int bit = 63 - lrt_clzll(x);
    /* sorted: a prefix has the bit clear, the suffix has it set */
    uint32_t lo = 0, hi = num - 1;
    while (hi - lo > 1) {
        uint32_t m = lo + (hi - lo) / 2;
        if (((keys[first + m] >> 32) >> bit) & 1u) {
            hi = m;
        } else {
            lo = m;
        }
    }
    return hi;
}

/* Split a chunk-aligned LBVH range [first, first+num) at the highest differing
 * Morton bit, rounded to a chunk boundary. first is a multiple of lbvh_leaf. */
static uint32_t tri_lbvh_chunk_split(const tri_build_ctx *c, uint32_t first,
                                     uint32_t num) {
    const uint32_t leaf = c->lbvh_leaf ? c->lbvh_leaf : 1u;
    const uint32_t first_chunk = first / leaf;
    const uint32_t nchunks = (num + leaf - 1u) / leaf;
    uint32_t mid = tri_lbvh_find_split(c->lbvh_keys, first, num);
    uint32_t chunk = (first + mid) / leaf;
    if (chunk <= first_chunk) chunk = first_chunk + 1u;
    if (chunk >= first_chunk + nchunks) chunk = first_chunk + nchunks - 1u;
    return chunk * leaf - first;
}

/* Build a subtree over the Morton-sorted range [first, first+num); returns
 * the node index and writes the subtree bounds to lo_out/hi_out. */
static uint32_t tri_lbvh_range(tri_build_ctx *c, uint32_t first, uint32_t num,
                               float lo_out[3], float hi_out[3]) {
    if (c->failed) return 0;
    if (c->node_next >= c->node_end) {
        c->failed = 1;
        return 0;
    }
    uint32_t node_idx = c->node_next++;
    tri_bnode *node = &c->bnodes[node_idx];

    if (num <= c->lbvh_leaf) {
        float lo[3], hi[3];
        tri_box_reset(lo, hi);
        for (uint32_t i = 0; i < num; i++) {
            uint32_t p = c->indices[first + i];
            tri_box_expand(lo, hi, &c->plo[(size_t)p * 3], &c->phi[(size_t)p * 3]);
        }
        for (int a = 0; a < 3; a++) {
            node->lo[a] = lo_out[a] = lo[a];
            node->hi[a] = hi_out[a] = hi[a];
        }
        node->a = first;
        node->b = 0;
        node->count = num;
        return node_idx;
    }

    uint32_t mid = c->lbvh_chunked
                       ? tri_lbvh_chunk_split(c, first, num)
                       : tri_lbvh_find_split(c->lbvh_keys, first, num);
    float llo[3], lhi[3], rlo[3], rhi[3];
    uint32_t left = tri_lbvh_range(c, first, mid, llo, lhi);
    uint32_t right = tri_lbvh_range(c, first + mid, num - mid, rlo, rhi);
    if (c->failed) return 0;

    node = &c->bnodes[node_idx];
    for (int a = 0; a < 3; a++) {
        node->lo[a] = lo_out[a] = tri_minf(llo[a], rlo[a]);
        node->hi[a] = hi_out[a] = tri_maxf(lhi[a], rhi[a]);
    }
    node->a = left;
    node->b = right;
    node->count = 0;
    return node_idx;
}

/* Quantize centroids to a 1024^3 grid over the centroid bounds and emit
 * (morton30 << 32) | prim keys. */
typedef struct tri_morton_job {
    const tri_build_ctx *c;
    uint64_t *keys;
    float base[3];
    float scale[3];
} tri_morton_job;

static void tri_morton_chunk_impl(const tri_morton_job *j, uint32_t begin,
                                  uint32_t end) {
    const float *cen = j->c->cen;
    for (uint32_t i = begin; i < end; i++) {
        uint32_t q[3];
        for (int a = 0; a < 3; a++) {
            float v = (cen[(size_t)i * 3 + a] - j->base[a]) * j->scale[a];
            int32_t qi = (int32_t)v;
            if (qi < 0) qi = 0;
            if (qi > 1023) qi = 1023;
            q[a] = (uint32_t)qi;
        }
        uint32_t morton = (tri_morton_expand10(q[0]) << 2) |
                          (tri_morton_expand10(q[1]) << 1) |
                          tri_morton_expand10(q[2]);
        j->keys[i] = ((uint64_t)morton << 32) | (uint64_t)i;
    }
}

#if LRT_TRI_HAS_THREADS
static void tri_morton_chunk(void *arg, unsigned chunk, uint32_t begin,
                             uint32_t end) {
    (void)chunk;
    tri_morton_chunk_impl((const tri_morton_job *)arg, begin, end);
}
#endif

static void tri_morton_encode(const tri_build_ctx *c, uint64_t *keys,
                              unsigned threads) {
    tri_morton_job j;
    j.c = c;
    j.keys = keys;
    /* centroid bounds (cheap serial reduction) */
    float clo[3], chi[3];
    tri_box_reset(clo, chi);
    for (size_t i = 0; i < c->ntris; i++) {
        for (int a = 0; a < 3; a++) {
            float v = c->cen[i * 3 + a];
            clo[a] = tri_minf(clo[a], v);
            chi[a] = tri_maxf(chi[a], v);
        }
    }
    for (int a = 0; a < 3; a++) {
        float ext = chi[a] - clo[a];
        j.base[a] = clo[a];
        j.scale[a] = ext > 0.0f ? 1024.0f / ext : 0.0f;
    }
#if LRT_TRI_HAS_THREADS
    if (threads > 1 && c->ntris >= TRI_PAR_NODE_MIN) {
        tri_parallel_for((uint32_t)c->ntris, threads, tri_morton_chunk, &j);
        return;
    }
#else
    (void)threads;
#endif
    tri_morton_chunk_impl(&j, 0, (uint32_t)c->ntris);
}

/* ---- Parallel binary build (C11 threads) ---------------------------------
 *
 * A serial frontier expansion splits the root task until there are enough
 * subtree tasks to feed the workers, then each task is built independently:
 * disjoint indices range, private slice of the bnodes arena (a subtree over k
 * prims needs at most 2k-1 nodes), and a unique parent link to store its root
 * into. Workers pull tasks with an atomic cursor.
 */
typedef struct tri_build_task {
    uint32_t first, num, depth;
    uint32_t *parent_slot; /* &bnodes[parent].a or .b (unique per task) */
} tri_build_task;

#if LRT_TRI_HAS_THREADS
typedef struct tri_build_pool {
    const tri_build_ctx *proto;
    tri_build_task *tasks;
    uint32_t ntasks;
    atomic_uint next_task;
    /* per-task arena slices, precomputed */
    uint32_t *slice_base;
    atomic_int failed;
    int lbvh; /* tasks run tri_lbvh_range instead of tri_build_recursive */
} tri_build_pool;

static int tri_build_worker(void *arg) {
    tri_build_pool *pool = (tri_build_pool *)arg;
    for (;;) {
        uint32_t t = atomic_fetch_add_explicit(&pool->next_task, 1u,
                                               memory_order_relaxed);
        if (t >= pool->ntasks) break;
        const tri_build_task *task = &pool->tasks[t];
        tri_build_ctx c = *pool->proto;
        c.par_threads = 0; /* subtree tasks are already parallel; no nesting */
        c.node_next = pool->slice_base[t];
        c.node_end = pool->slice_base[t] + 2u * task->num;
        uint32_t root;
        if (pool->lbvh) {
            float lo[3], hi[3];
            root = tri_lbvh_range(&c, task->first, task->num, lo, hi);
        } else {
            root = tri_build_recursive(&c, task->first, task->num, task->depth);
        }
        if (c.failed) {
            atomic_store_explicit(&pool->failed, 1, memory_order_relaxed);
            break;
        }
        *task->parent_slot = root;
    }
    return 0;
}
#endif /* !__STDC_NO_THREADS__ */

/* Build the binary tree over all primitives, using up to num_threads workers.
 * Returns the root node index, or fails via c->failed. */
static uint32_t tri_build_binary(tri_build_ctx *c, unsigned num_threads) {
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && c->ntris >= 4096) {
        /* Serial frontier expansion: always expand the largest task. */
        enum { MAX_TASKS = 256 };
        tri_build_task tasks[MAX_TASKS];
        uint32_t root_slot = LRT_TRI_NO_HIT; /* root task writes here */
        uint32_t ntasks = 0;
        unsigned target = num_threads * 8u;
        if (target > MAX_TASKS) target = MAX_TASKS;

        tasks[ntasks++] = (tri_build_task){0, (uint32_t)c->ntris, 0, &root_slot};

        while (ntasks > 0 && ntasks < target) {
            /* pick the largest pending task that is splittable */
            uint32_t big = 0;
            for (uint32_t i = 1; i < ntasks; i++) {
                if (tasks[i].num > tasks[big].num) big = i;
            }
            if (tasks[big].num <= c->max_leaf * 4u) break;

            tri_build_task task = tasks[big];
            uint32_t mid;
            uint32_t node_idx =
                tri_build_node(c, task.first, task.num, task.depth, &mid);
            if (c->failed) return 0;
            *task.parent_slot = node_idx;
            if (mid == 0) {
                /* became a leaf: drop the task */
                tasks[big] = tasks[--ntasks];
                continue;
            }
            tri_bnode *node = &c->bnodes[node_idx];
            tasks[big] = (tri_build_task){task.first, mid, task.depth + 1,
                                          &node->a};
            tasks[ntasks++] = (tri_build_task){task.first + mid, task.num - mid,
                                               task.depth + 1, &node->b};
        }

        /* Largest-first order so the biggest subtree never starts last
         * (longest-processing-time schedule). */
        for (uint32_t i = 1; i < ntasks; i++) {
            tri_build_task key = tasks[i];
            uint32_t k = i;
            while (k > 0 && tasks[k - 1].num < key.num) {
                tasks[k] = tasks[k - 1];
                k--;
            }
            tasks[k] = key;
        }

        /* Assign each task a private arena slice of 2*num nodes. */
        uint32_t slice_base[MAX_TASKS];
        uint32_t cursor = c->node_next;
        int fits = 1;
        for (uint32_t i = 0; i < ntasks; i++) {
            slice_base[i] = cursor;
            if (2u * tasks[i].num > c->node_end - cursor) {
                fits = 0;
                break;
            }
            cursor += 2u * tasks[i].num;
        }

        if (fits && ntasks > 1) {
            tri_build_pool pool;
            pool.proto = c;
            pool.tasks = tasks;
            pool.ntasks = ntasks;
            atomic_init(&pool.next_task, 0u);
            pool.slice_base = slice_base;
            atomic_init(&pool.failed, 0);
            pool.lbvh = 0;

            thrd_t tids[64];
            unsigned nthr = num_threads < 64u ? num_threads : 64u;
            if (nthr > ntasks) nthr = ntasks;
            unsigned spawned = 0;
            for (unsigned i = 0; i + 1 < nthr; i++) {
                if (thrd_create(&tids[i], tri_build_worker, &pool) ==
                    thrd_success) {
                    spawned++;
                } else {
                    break;
                }
            }
            tri_build_worker(&pool); /* this thread works too */
            for (unsigned i = 0; i < spawned; i++) thrd_join(tids[i], NULL);

            if (atomic_load(&pool.failed)) {
                c->failed = 1;
                return 0;
            }
            return root_slot;
        }
        /* fall through to serial on slicing failure or a single task */
        if (ntasks >= 1 && root_slot == LRT_TRI_NO_HIT) {
            /* root task never expanded: build it serially below */
        }
        if (root_slot != LRT_TRI_NO_HIT) {
            /* frontier was partially expanded; finish remaining tasks serially */
            for (uint32_t i = 0; i < ntasks; i++) {
                uint32_t r = tri_build_recursive(c, tasks[i].first, tasks[i].num,
                                                 tasks[i].depth);
                if (c->failed) return 0;
                *tasks[i].parent_slot = r;
            }
            return root_slot;
        }
    }
#else
    (void)num_threads;
#endif
    return tri_build_recursive(c, 0, (uint32_t)c->ntris, 0);
}

/* LBVH counterpart of tri_build_binary: indices[] are already Morton-sorted
 * and c->lbvh_keys is set. Frontier expansion is a binary search per split
 * (no O(N) binning/partition), so it parallelizes much better; frontier node
 * bounds are filled in afterwards from their children (reverse creation
 * order: children are always created after their parent). */
static uint32_t tri_build_lbvh(tri_build_ctx *c, unsigned num_threads) {
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && c->ntris >= 4096) {
        enum { MAX_TASKS = 256 };
        tri_build_task tasks[MAX_TASKS];
        uint32_t fixup[MAX_TASKS];
        uint32_t nfix = 0;
        uint32_t root_slot = LRT_TRI_NO_HIT;
        uint32_t ntasks = 0;
        unsigned target = num_threads * 8u;
        if (target > MAX_TASKS) target = MAX_TASKS;

        tasks[ntasks++] = (tri_build_task){0, (uint32_t)c->ntris, 0, &root_slot};

        while (ntasks > 0 && ntasks < target) {
            uint32_t big = 0;
            for (uint32_t i = 1; i < ntasks; i++) {
                if (tasks[i].num > tasks[big].num) big = i;
            }
            if (tasks[big].num <= c->lbvh_leaf * 4u) break;

            tri_build_task task = tasks[big];
            if (c->node_next >= c->node_end) {
                c->failed = 1;
                return 0;
            }
            uint32_t node_idx = c->node_next++;
            tri_bnode *node = &c->bnodes[node_idx];
            node->count = 0; /* bounds deferred to the fixup pass */
            *task.parent_slot = node_idx;
            fixup[nfix++] = node_idx;

            uint32_t mid = c->lbvh_chunked
                               ? tri_lbvh_chunk_split(c, task.first, task.num)
                               : tri_lbvh_find_split(c->lbvh_keys, task.first,
                                                     task.num);
            tasks[big] = (tri_build_task){task.first, mid, task.depth + 1,
                                          &node->a};
            tasks[ntasks++] = (tri_build_task){task.first + mid, task.num - mid,
                                               task.depth + 1, &node->b};
        }

        for (uint32_t i = 1; i < ntasks; i++) { /* LPT order */
            tri_build_task key = tasks[i];
            uint32_t k = i;
            while (k > 0 && tasks[k - 1].num < key.num) {
                tasks[k] = tasks[k - 1];
                k--;
            }
            tasks[k] = key;
        }

        uint32_t slice_base[MAX_TASKS];
        uint32_t cursor = c->node_next;
        int fits = 1;
        for (uint32_t i = 0; i < ntasks; i++) {
            slice_base[i] = cursor;
            if (2u * tasks[i].num > c->node_end - cursor) {
                fits = 0;
                break;
            }
            cursor += 2u * tasks[i].num;
        }

        if (fits && ntasks > 1) {
            tri_build_pool pool;
            pool.proto = c;
            pool.tasks = tasks;
            pool.ntasks = ntasks;
            atomic_init(&pool.next_task, 0u);
            pool.slice_base = slice_base;
            atomic_init(&pool.failed, 0);
            pool.lbvh = 1;

            thrd_t tids[64];
            unsigned nthr = num_threads < 64u ? num_threads : 64u;
            if (nthr > ntasks) nthr = ntasks;
            unsigned spawned = 0;
            for (unsigned i = 0; i + 1 < nthr; i++) {
                if (thrd_create(&tids[i], tri_build_worker, &pool) ==
                    thrd_success) {
                    spawned++;
                } else {
                    break;
                }
            }
            tri_build_worker(&pool);
            for (unsigned i = 0; i < spawned; i++) thrd_join(tids[i], NULL);

            if (atomic_load(&pool.failed)) {
                c->failed = 1;
                return 0;
            }
            /* Bounds fixup: reverse creation order guarantees children (later
             * frontier nodes or worker-built subtree roots) are final. */
            for (uint32_t i = nfix; i-- > 0;) {
                tri_bnode *n = &c->bnodes[fixup[i]];
                const tri_bnode *l = &c->bnodes[n->a];
                const tri_bnode *r = &c->bnodes[n->b];
                for (int a = 0; a < 3; a++) {
                    n->lo[a] = tri_minf(l->lo[a], r->lo[a]);
                    n->hi[a] = tri_maxf(l->hi[a], r->hi[a]);
                }
            }
            return root_slot;
        }
        if (root_slot != LRT_TRI_NO_HIT) {
            /* slicing failed after partial expansion: finish serially */
            for (uint32_t i = 0; i < ntasks; i++) {
                float lo[3], hi[3];
                uint32_t r = tri_lbvh_range(c, tasks[i].first, tasks[i].num, lo, hi);
                if (c->failed) return 0;
                *tasks[i].parent_slot = r;
            }
            for (uint32_t i = nfix; i-- > 0;) {
                tri_bnode *n = &c->bnodes[fixup[i]];
                const tri_bnode *l = &c->bnodes[n->a];
                const tri_bnode *r = &c->bnodes[n->b];
                for (int a = 0; a < 3; a++) {
                    n->lo[a] = tri_minf(l->lo[a], r->lo[a]);
                    n->hi[a] = tri_maxf(l->hi[a], r->hi[a]);
                }
            }
            return root_slot;
        }
    }
#else
    (void)num_threads;
#endif
    float lo[3], hi[3];
    return tri_lbvh_range(c, 0, (uint32_t)c->ntris, lo, hi);
}

/* ---- SBVH (spatial splits) build ------------------------------------------
 *
 * LRT_TRI_BUILD_HQ: binned object SAH plus spatial splits (Stich et al.,
 * HPG 2009). A primitive reference straddling a chosen split plane is
 * duplicated into both children with plane-clipped bounds, removing the
 * child-box overlap that costs short (shadow) rays the most. References are
 * AABB-clipped; leaves store original prim ids, so a triangle may simply be
 * tested by more than one leaf - no other correctness impact.
 *
 * Ranges live in a shared refs array with slack distributed proportionally
 * to the children (extended ranges), so duplication never reallocates; when
 * a range's slack is exhausted the node falls back to an object split.
 */
#define TRI_SBVH_SPATIAL_BINS 32u
#define TRI_SBVH_ALPHA 1e-5f    /* overlap/root-area gate for spatial split */
#define TRI_SBVH_SPLIT_FACTOR 2 /* refs capacity = factor * ntris */

typedef struct tri_pref {
    float lo[3], hi[3];
    uint32_t prim;
    uint32_t _pad;
} tri_pref; /* 32 bytes */

typedef struct tri_sbvh_ctx {
    tri_pref *refs;    /* cap slots, ranges with slack */
    tri_pref *scratch; /* cap slots, spatial-split staging */
    uint32_t cap;
    tri_bnode *bnodes;
    uint32_t node_next, node_end;
    uint32_t max_leaf;
    uint32_t block_shift;
    float root_area;
    uint32_t emit_total; /* sum of leaf reference counts */
    uint32_t dbg_spatial, dbg_object, dbg_sp_considered;
    int failed;
} tri_sbvh_ctx;

static uint32_t tri_sbvh_make_leaf(tri_sbvh_ctx *c, uint32_t node_idx,
                                   uint32_t first, uint32_t num,
                                   const float nlo[3], const float nhi[3]) {
    tri_bnode *node = &c->bnodes[node_idx];
    for (int a = 0; a < 3; a++) {
        node->lo[a] = nlo[a];
        node->hi[a] = nhi[a];
    }
    node->a = first;
    node->b = 0;
    node->count = num;
    c->emit_total += num;
    return node_idx;
}

static uint32_t tri_sbvh_recursive(tri_sbvh_ctx *c, uint32_t first,
                                   uint32_t num, uint32_t avail,
                                   uint32_t depth) {
    if (c->failed) return 0;
    if (c->node_next >= c->node_end) {
        c->failed = 1;
        return 0;
    }

    tri_pref *refs = c->refs;

    /* Node + centroid bounds. */
    float nlo[3], nhi[3], clo[3], chi[3];
    tri_box_reset(nlo, nhi);
    tri_box_reset(clo, chi);
    for (uint32_t i = 0; i < num; i++) {
        const tri_pref *r = &refs[first + i];
        tri_box_expand(nlo, nhi, r->lo, r->hi);
        for (int a = 0; a < 3; a++) {
            float ce = 0.5f * (r->lo[a] + r->hi[a]);
            clo[a] = tri_minf(clo[a], ce);
            chi[a] = tri_maxf(chi[a], ce);
        }
    }

    uint32_t node_idx = c->node_next++;
    uint32_t block_width = 1u << c->block_shift;
    uint32_t always_leaf = c->max_leaf < block_width ? c->max_leaf : block_width;
    if (num <= always_leaf) {
        return tri_sbvh_make_leaf(c, node_idx, first, num, nlo, nhi);
    }

    float parent_area = tri_surface_area(nlo, nhi);
    if (parent_area <= 0.0f) parent_area = 1.0f;

    /* --- Binned object split (all 3 axes, one pass). --- */
    int obj_axis = -1;
    float obj_pos = 0.0f;
    float obj_cost = TRI_INF_F;
    float obj_llo[3], obj_lhi[3], obj_rlo[3], obj_rhi[3]; /* overlap gate */
    int best_bin = -1;
    int use_median = depth >= TRI_MEDIAN_DEPTH;

    if (!use_median) {
        tri_bin bins[3][TRI_NUM_BINS];
        float amin[3], ascale[3];
        int axis_ok[3];
        for (int a = 0; a < 3; a++) {
            amin[a] = clo[a];
            float ext = chi[a] - clo[a];
            axis_ok[a] = ext > 1e-6f;
            ascale[a] = axis_ok[a] ? (float)TRI_NUM_BINS / ext : 0.0f;
            for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                tri_box_reset(bins[a][b].lo, bins[a][b].hi);
                bins[a][b].count = 0;
            }
        }
        for (uint32_t i = 0; i < num; i++) {
            const tri_pref *r = &refs[first + i];
            for (int a = 0; a < 3; a++) {
                if (!axis_ok[a]) continue;
                float cen = 0.5f * (r->lo[a] + r->hi[a]);
                uint32_t b = (uint32_t)((cen - amin[a]) * ascale[a]);
                if (b >= TRI_NUM_BINS) b = TRI_NUM_BINS - 1;
                tri_box_expand(bins[a][b].lo, bins[a][b].hi, r->lo, r->hi);
                bins[a][b].count++;
            }
        }
        for (int a = 0; a < 3; a++) {
            if (!axis_ok[a]) continue;
            float left_area[TRI_NUM_BINS];
            uint32_t left_cnt[TRI_NUM_BINS];
            float run_lo[3], run_hi[3];
            uint32_t run = 0;
            tri_box_reset(run_lo, run_hi);
            for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                tri_box_expand(run_lo, run_hi, bins[a][b].lo, bins[a][b].hi);
                run += bins[a][b].count;
                left_area[b] = tri_surface_area(run_lo, run_hi);
                left_cnt[b] = run;
            }
            tri_box_reset(run_lo, run_hi);
            run = 0;
            for (uint32_t b = TRI_NUM_BINS - 1; b > 0; b--) {
                tri_box_expand(run_lo, run_hi, bins[a][b].lo, bins[a][b].hi);
                run += bins[a][b].count;
                uint32_t lc = left_cnt[b - 1];
                if (lc == 0 || run == 0) continue;
                float cost = TRI_TRAV_COST +
                             TRI_ISECT_COST *
                                 (tri_sah_blocks(lc, c->block_shift) *
                                      left_area[b - 1] +
                                  tri_sah_blocks(run, c->block_shift) *
                                      tri_surface_area(run_lo, run_hi)) /
                                 parent_area;
                if (cost < obj_cost) {
                    obj_cost = cost;
                    obj_axis = a;
                    obj_pos = amin[a] + (float)b / ascale[a];
                    best_bin = (int)b;
                }
            }
        }
        /* Best object split's child bounds, for the overlap gate. */
        if (obj_axis >= 0) {
            tri_box_reset(obj_llo, obj_lhi);
            tri_box_reset(obj_rlo, obj_rhi);
            for (uint32_t b = 0; b < TRI_NUM_BINS; b++) {
                if ((int)b < best_bin) {
                    tri_box_expand(obj_llo, obj_lhi, bins[obj_axis][b].lo,
                                   bins[obj_axis][b].hi);
                } else {
                    tri_box_expand(obj_rlo, obj_rhi, bins[obj_axis][b].lo,
                                   bins[obj_axis][b].hi);
                }
            }
        }
    }

    /* --- Spatial split, gated on object-split child overlap. --- */
    int sp_axis = -1;
    float sp_pos = 0.0f;
    float sp_cost = TRI_INF_F;
    if (obj_axis >= 0 && avail > num) {
        float ov_lo[3], ov_hi[3];
        int overlapping = 1;
        for (int a = 0; a < 3; a++) {
            ov_lo[a] = tri_maxf(obj_llo[a], obj_rlo[a]);
            ov_hi[a] = tri_minf(obj_lhi[a], obj_rhi[a]);
            if (ov_lo[a] > ov_hi[a]) overlapping = 0;
        }
        if (overlapping &&
            tri_surface_area(ov_lo, ov_hi) / c->root_area > TRI_SBVH_ALPHA) {
            for (int a = 0; a < 3; a++) {
                float ext = nhi[a] - nlo[a];
                if (ext <= 1e-6f) continue;
                float bin_w = ext / (float)TRI_SBVH_SPATIAL_BINS;
                float inv_bin_w = (float)TRI_SBVH_SPATIAL_BINS / ext;
                float blo[TRI_SBVH_SPATIAL_BINS][3], bhi[TRI_SBVH_SPATIAL_BINS][3];
                uint32_t enter[TRI_SBVH_SPATIAL_BINS], leave[TRI_SBVH_SPATIAL_BINS];
                for (uint32_t b = 0; b < TRI_SBVH_SPATIAL_BINS; b++) {
                    tri_box_reset(blo[b], bhi[b]);
                    enter[b] = leave[b] = 0;
                }
                for (uint32_t i = 0; i < num; i++) {
                    const tri_pref *r = &refs[first + i];
                    int b0 = (int)((r->lo[a] - nlo[a]) * inv_bin_w);
                    int b1 = (int)((r->hi[a] - nlo[a]) * inv_bin_w);
                    if (b0 < 0) b0 = 0;
                    if (b0 > (int)TRI_SBVH_SPATIAL_BINS - 1)
                        b0 = (int)TRI_SBVH_SPATIAL_BINS - 1;
                    if (b1 < b0) b1 = b0;
                    if (b1 > (int)TRI_SBVH_SPATIAL_BINS - 1)
                        b1 = (int)TRI_SBVH_SPATIAL_BINS - 1;
                    enter[b0]++;
                    leave[b1]++;
                    for (int b = b0; b <= b1; b++) {
                        float cl[3], ch[3];
                        for (int k = 0; k < 3; k++) {
                            cl[k] = r->lo[k];
                            ch[k] = r->hi[k];
                        }
                        cl[a] = tri_maxf(cl[a], nlo[a] + (float)b * bin_w);
                        ch[a] = tri_minf(ch[a], nlo[a] + (float)(b + 1) * bin_w);
                        tri_box_expand(blo[b], bhi[b], cl, ch);
                    }
                }
                float left_area[TRI_SBVH_SPATIAL_BINS];
                uint32_t left_cnt[TRI_SBVH_SPATIAL_BINS];
                float run_lo[3], run_hi[3];
                uint32_t run = 0;
                tri_box_reset(run_lo, run_hi);
                for (uint32_t b = 0; b < TRI_SBVH_SPATIAL_BINS; b++) {
                    tri_box_expand(run_lo, run_hi, blo[b], bhi[b]);
                    run += enter[b];
                    left_area[b] = tri_surface_area(run_lo, run_hi);
                    left_cnt[b] = run;
                }
                tri_box_reset(run_lo, run_hi);
                run = 0;
                for (uint32_t b = TRI_SBVH_SPATIAL_BINS - 1; b > 0; b--) {
                    tri_box_expand(run_lo, run_hi, blo[b], bhi[b]);
                    run += leave[b];
                    uint32_t lc = left_cnt[b - 1];
                    if (lc == 0 || run == 0) continue;
                    float cost = TRI_TRAV_COST +
                                 TRI_ISECT_COST *
                                     (tri_sah_blocks(lc, c->block_shift) *
                                          left_area[b - 1] +
                                      tri_sah_blocks(run, c->block_shift) *
                                          tri_surface_area(run_lo, run_hi)) /
                                     parent_area;
                    if (cost < sp_cost) {
                        sp_cost = cost;
                        sp_axis = a;
                        sp_pos = nlo[a] + (float)b * bin_w;
                    }
                }
            }
        }
    }

    /* --- Leaf if neither split beats testing everything here (the forced
     * median path below handles oversized degenerate clusters). --- */
    float leaf_cost = TRI_ISECT_COST * tri_sah_blocks(num, c->block_shift);
    float best_cost = obj_cost < sp_cost ? obj_cost : sp_cost;
    if (num <= c->max_leaf &&
        ((obj_axis < 0 && sp_axis < 0 && !use_median) ||
         best_cost >= leaf_cost)) {
        return tri_sbvh_make_leaf(c, node_idx, first, num, nlo, nhi);
    }

    uint32_t l_first = first, l_num = 0, l_avail = 0;
    uint32_t r_first = 0, r_num = 0, r_avail = 0;
    int did_split = 0;

    /* Past TRI_MAX_DEPTH, split evenly by count (as the binned builder does):
     * the spatial-median split below does not halve the reference count, so
     * an adversarial layout could otherwise recurse (~3.5 KB per frame) and
     * build a tree deeper than the traversal stacks hold. */
    const int force_count_median = depth + 1 >= TRI_MAX_DEPTH;
    if (force_count_median) sp_axis = -1;

    if (sp_axis >= 0) c->dbg_sp_considered++;
#ifdef TRI_SBVH_DEBUG
    if (depth <= 2) {
        fprintf(stderr,
                "sbvh d%u num %u: obj_cost %.1f (axis %d) sp_cost %.1f (axis %d)\n",
                depth, num, (double)obj_cost, obj_axis, (double)sp_cost, sp_axis);
    }
#endif
    if (sp_axis >= 0 && sp_cost < obj_cost) {
        /* Spatial split: classify into scratch (lefts bottom-up, rights
         * top-down), duplicating straddlers with plane-clipped bounds, then
         * copy into the slack-extended range. Falls back to the object split
         * when slack is insufficient or the split degenerates. */
        tri_pref *sc = c->scratch;
        uint32_t nl = 0;
        uint32_t nr_end = avail;
        int room = 1;
        for (uint32_t i = 0; i < num; i++) {
            const tri_pref *r = &refs[first + i];
            if (nl + (avail - nr_end) + 2 > avail) {
                room = 0;
                break;
            }
            if (r->hi[sp_axis] <= sp_pos) {
                sc[nl++] = *r;
            } else if (r->lo[sp_axis] >= sp_pos) {
                sc[--nr_end] = *r;
            } else {
                tri_pref l = *r, rr = *r;
                l.hi[sp_axis] = sp_pos;
                rr.lo[sp_axis] = sp_pos;
                sc[nl++] = l;
                sc[--nr_end] = rr;
            }
        }
        uint32_t nr = avail - nr_end;
        if (room && nl >= 1 && nr >= 1 && (nl < num || nr < num) &&
            nl + nr <= avail) {
            uint32_t slack = avail - (nl + nr);
            l_num = nl;
            l_avail = nl + (uint32_t)((uint64_t)slack * nl / (nl + nr));
            r_num = nr;
            r_avail = avail - l_avail;
            r_first = first + l_avail;
            memcpy(refs + first, sc, (size_t)nl * sizeof(tri_pref));
            memcpy(refs + r_first, sc + nr_end, (size_t)nr * sizeof(tri_pref));
            did_split = 1;
            c->dbg_spatial++;
        }
    }

    if (!did_split) {
        c->dbg_object++;
        /* Object split (in-place partition by centroid). */
        int axis;
        float pos;
        if (obj_axis >= 0 && !use_median) {
            axis = obj_axis;
            pos = obj_pos;
        } else {
            axis = tri_longest_axis(clo, chi);
            pos = 0.5f * (clo[axis] + chi[axis]);
        }
        uint32_t mid = 0;
        for (uint32_t i = 0; i < num; i++) {
            tri_pref *r = &refs[first + i];
            if (0.5f * (r->lo[axis] + r->hi[axis]) < pos) {
                tri_pref tmp = *r;
                *r = refs[first + mid];
                refs[first + mid] = tmp;
                mid++;
            }
        }
        if (mid == 0 || mid == num || force_count_median) mid = num / 2;
        uint32_t slack = avail - num;
        l_num = mid;
        l_avail = mid + (uint32_t)((uint64_t)slack * mid / num);
        r_num = num - mid;
        r_avail = avail - l_avail;
        r_first = first + l_avail;
        memmove(refs + r_first, refs + first + mid,
                (size_t)r_num * sizeof(tri_pref));
    }

    uint32_t left = tri_sbvh_recursive(c, l_first, l_num, l_avail, depth + 1);
    uint32_t right = tri_sbvh_recursive(c, r_first, r_num, r_avail, depth + 1);
    if (c->failed) return 0;

    tri_bnode *node = &c->bnodes[node_idx];
    for (int a = 0; a < 3; a++) {
        node->lo[a] = nlo[a];
        node->hi[a] = nhi[a];
    }
    node->a = left;
    node->b = right;
    node->count = 0;
    return node_idx;
}

/* Build the binary SBVH; rewrites bc->indices so binary leaves reference the
 * (possibly duplicated) prim ids, and reports the leaf-reference total for
 * sizing the collapse outputs. Returns the root index or fails via
 * bc->failed. */
static uint32_t tri_build_sbvh(tri_build_ctx *bc, uint32_t *emit_total) {
    size_t ntris = bc->ntris;
    uint32_t cap = (uint32_t)(ntris * TRI_SBVH_SPLIT_FACTOR);
    if (cap < 16u) cap = 16u;

    tri_sbvh_ctx c;
    memset(&c, 0, sizeof(c));
    c.refs = (tri_pref *)calloc(cap, sizeof(tri_pref));
    c.scratch = (tri_pref *)malloc((size_t)cap * sizeof(tri_pref));
    c.cap = cap;
    c.bnodes = bc->bnodes;
    c.node_next = bc->node_next;
    c.node_end = bc->node_end;
    c.max_leaf = bc->max_leaf;
    c.block_shift = bc->block_shift;
    if (!c.refs || !c.scratch) {
        free(c.refs);
        free(c.scratch);
        bc->failed = 1;
        return 0;
    }

    float root_lo[3], root_hi[3];
    tri_box_reset(root_lo, root_hi);
    for (size_t i = 0; i < ntris; i++) {
        tri_pref *r = &c.refs[i];
        for (int a = 0; a < 3; a++) {
            r->lo[a] = bc->plo[i * 3 + a];
            r->hi[a] = bc->phi[i * 3 + a];
        }
        r->prim = (uint32_t)i;
        tri_box_expand(root_lo, root_hi, r->lo, r->hi);
    }
    c.root_area = tri_surface_area(root_lo, root_hi);
    if (c.root_area <= 0.0f) c.root_area = 1.0f;

    uint32_t root = tri_sbvh_recursive(&c, 0, (uint32_t)ntris, cap, 0);

#ifdef TRI_SBVH_DEBUG
    fprintf(stderr, "sbvh: %u spatial, %u object, %u considered, emit %u/%zu\n",
            c.dbg_spatial, c.dbg_object, c.dbg_sp_considered, c.emit_total,
            ntris);
#endif
    bc->node_next = c.node_next;
    if (c.failed) {
        free(c.refs);
        free(c.scratch);
        bc->failed = 1;
        return 0;
    }

    /* Leaves reference ranges of the refs array; expose the prim ids through
     * bc->indices for the (unchanged) leaf emission. calloc'd refs keep dead
     * slack slots at prim 0, which no leaf references. */
    uint32_t *idx = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    if (!idx) {
        free(c.refs);
        free(c.scratch);
        bc->failed = 1;
        return 0;
    }
    for (uint32_t i = 0; i < cap; i++) idx[i] = c.refs[i].prim;
    free(bc->indices);
    bc->indices = idx;

    free(c.refs);
    free(c.scratch);
    *emit_total = c.emit_total;
    return root;
}

/* ------------------------------------------------------------------------- */
/* Collapse binary -> wide BVH.                                              */
/* ------------------------------------------------------------------------- */

typedef struct tri_collapse_ctx {
    const tri_build_ctx *bc;
    lrt_tri_scene *s;
    uint32_t node_cap;
    uint32_t block_cap;
    float root_area;
    double sah_inner; /* sum SA(node)/SA(root) */
    double sah_leaf;  /* sum SA(leaf)*count/SA(root) */
    uint32_t leaf_count;
    uint32_t max_depth;
    int width;
    int quantized;
    int qnode; /* node-bound quant format (s->qnode) */
    int failed;
} tri_collapse_ctx;

/* Conservative 8-bit quantization of a child bound onto the parent grid:
 * decoded lo never exceeds the true lo, decoded hi never undershoots. */
static inline uint8_t tri_quantize_lo(float v, float org, float scale,
                                      float inv_scale) {
    if (scale <= 0.0f) return 0;
    float f = (v - org) * inv_scale;
    int q = (int)f;
    if (q < 0) q = 0;
    if (q > 255) q = 255;
    while (q > 0 && org + (float)q * scale > v) q--;
    return (uint8_t)q;
}

static inline uint8_t tri_quantize_hi(float v, float org, float scale,
                                      float inv_scale) {
    if (scale <= 0.0f) return 0; /* zero extent: decode == org == v */
    float f = (v - org) * inv_scale;
    int q = (int)f + 1;
    if (q < 0) q = 0;
    if (q > 255) q = 255;
    while (q < 255 && org + (float)q * scale < v) q++;
    return (uint8_t)q;
}

/* ---- Quantized-triangle vertex codecs (scalar reference) ---------------- */

/* E2M1 (4-bit float) value table: codes 0..7 positive, 8..15 negated. */
static const float g_tri_e2m1[16] = {0.0f,  0.5f,  1.0f,  1.5f,  2.0f,
                                     3.0f,  4.0f,  6.0f,  0.0f,  -0.5f,
                                     -1.0f, -1.5f, -2.0f, -3.0f, -4.0f, -6.0f};
#define TRI_E2M1_MAX 6.0f

/* E4M3 (1-4-3, bias 7) decode of a nonnegative code to float. */
static inline float tri_e4m3_decode(uint8_t q) {
    uint32_t e = (uint32_t)(q >> 3) & 0xFu, m = (uint32_t)q & 0x7u;
    if (e == 0u) return (float)m * (1.0f / 512.0f); /* subnormal: m * 2^-9 */
    uint32_t bits = ((e + 120u) << 23) | (m << 20);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static inline uint8_t tri_e4m3_encode(float n) {
    if (!(n > 0.0f)) return 0u;
    if (n >= 448.0f) return 0x7Eu;
    uint32_t b;
    memcpy(&b, &n, 4);
    int E = (int)((b >> 23) & 0xFFu) - 127 + 7;
    uint32_t m = (b >> 20) & 0x7u;
    uint32_t rnd = (b >> 19) & 1u;
    if (E >= 1) {
        uint32_t code = ((uint32_t)E << 3) | m;
        code += rnd;
        if (code > 0x7Eu) code = 0x7Eu;
        return (uint8_t)code;
    }
    int q = (int)(n * 512.0f + 0.5f); /* subnormal region */
    if (q > 7) q = 7;
    if (q < 0) q = 0;
    return (uint8_t)q;
}
/* nearest E2M1 code for a signed normalized value in [-1,1] (×TRI_E2M1_MAX). */
static inline uint8_t tri_e2m1_encode(float n) {
    float t = n * TRI_E2M1_MAX;
    int best = 0;
    float bestd = 1e30f;
    for (int i = 0; i < 16; i++) {
        float d = g_tri_e2m1[i] - t;
        d = d < 0 ? -d : d;
        if (d < bestd) {
            bestd = d;
            best = i;
        }
    }
    return (uint8_t)best;
}

static inline uint8_t tri_nib_get(const uint8_t *nib, int idx) {
    uint8_t byte = nib[idx >> 1];
    return (idx & 1) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 0x0F);
}
static inline void tri_nib_set(uint8_t *nib, int idx, uint8_t v) {
    uint8_t *byte = &nib[idx >> 1];
    if (idx & 1)
        *byte = (uint8_t)((*byte & 0x0F) | (v << 4));
    else
        *byte = (uint8_t)((*byte & 0xF0) | (v & 0x0F));
}

/* Decode the 3 vertices of quantized-leaf lane `lane`, format-dispatched. */
static inline void tri_qtri_decode_lane(const lrt_tri_scene *s, const void *blkv,
                                        int lane, float v0[3], float v1[3],
                                        float v2[3]) {
    float *vv[3] = {v0, v1, v2};
    if (s->qfmt == LRT_QTRI_Q16) {
        const lrt_qtri16 *b = (const lrt_qtri16 *)blkv;
        const uint16_t *q[9] = {b->qv0x, b->qv0y, b->qv0z, b->qv1x, b->qv1y,
                                b->qv1z, b->qv2x, b->qv2y, b->qv2z};
        for (int t = 0; t < 3; t++)
            for (int a = 0; a < 3; a++)
                vv[t][a] = s->qgrid_org[a] +
                           (float)q[t * 3 + a][lane] * s->qgrid_scale[a];
        return;
    }
    if (s->qfmt == LRT_QTRI_FP4) {
        const lrt_qtri4 *b = (const lrt_qtri4 *)blkv;
        for (int t = 0; t < 3; t++)
            for (int a = 0; a < 3; a++) {
                int c = t * 3 + a;
                uint8_t code = tri_nib_get(b->nib, c * 4 + lane);
                vv[t][a] = b->org[a] +
                           g_tri_e2m1[code] * (1.0f / TRI_E2M1_MAX) * b->scale[a];
            }
        return;
    }
    /* Q8 / FP8 */
    const lrt_qtri8 *b = (const lrt_qtri8 *)blkv;
    const uint8_t *q[9] = {b->qv0x, b->qv0y, b->qv0z, b->qv1x, b->qv1y,
                           b->qv1z, b->qv2x, b->qv2y, b->qv2z};
    int fp8 = (s->qfmt == LRT_QTRI_FP8);
    for (int t = 0; t < 3; t++)
        for (int a = 0; a < 3; a++) {
            uint8_t code = q[t * 3 + a][lane];
            float u = fp8 ? tri_e4m3_decode(code) : (float)code;
            vv[t][a] = b->org[a] + u * b->scale[a];
        }
}

/* Conservative dilation margin as a fraction of the leaf extent, per format
 * (covers the worst-case decode level spacing; tuned so the no-miss test
 * passes). Lossy uses 0. */
static inline float tri_qtri_mfrac(int fmt) {
    switch (fmt) {
        case LRT_QTRI_Q16: return 0.0005f;
        case LRT_QTRI_Q8: return 0.02f;
        case LRT_QTRI_FP8: return 0.10f;
        default: return 0.35f; /* FP4 */
    }
}

static inline int tri_iround(float f) {
    int q = (int)(f + (f >= 0.0f ? 0.5f : -0.5f));
    return q;
}

/* Encode one (already-dilated) coordinate into the format's integer code. */
static inline uint16_t tri_qtri_enc(int fmt, float v, float org, float scale,
                                    float half) {
    if (fmt == LRT_QTRI_Q16) {
        if (scale <= 0.0f) return 0;
        int q = tri_iround((v - org) / scale);
        if (q < 0) q = 0;
        if (q > 65535) q = 65535;
        return (uint16_t)q;
    }
    if (fmt == LRT_QTRI_FP4) {
        if (half <= 0.0f) return 0;
        float n = (v - org) / half; /* org=center, half=halfext, n in [-1,1] */
        if (n < -1.0f) n = -1.0f;
        if (n > 1.0f) n = 1.0f;
        return tri_e2m1_encode(n);
    }
    if (fmt == LRT_QTRI_FP8) {
        if (scale <= 0.0f) return 0;
        float n = (v - org) / scale; /* [0,1] */
        if (n < 0.0f) n = 0.0f;
        if (n > 1.0f) n = 1.0f;
        return tri_e4m3_encode(n);
    }
    /* Q8 */
    if (scale <= 0.0f) return 0;
    int q = tri_iround((v - org) / scale);
    if (q < 0) q = 0;
    if (q > 255) q = 255;
    return (uint8_t)q;
}

/* Emit one quantized-triangle block (up to 4 tris). prims[k]=NO_HIT marks a
 * padding lane. */
static void tri_qtri_emit_block(lrt_tri_scene *s, void *blkv,
                                const float vtx[4][9], const uint32_t prims[4]) {
    const int fmt = s->qfmt;
    const int cons = (s->qflags & LRT_QTRI_CONSERVATIVE) != 0;
    float work[4][9];
    /* 1. block bbox over true vertices. */
    float lo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
    float hi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
    for (int k = 0; k < 4; k++) {
        if (prims[k] == LRT_TRI_NO_HIT) continue;
        for (int j = 0; j < 9; j++) {
            int a = j % 3;
            float c = vtx[k][j];
            if (c < lo[a]) lo[a] = c;
            if (c > hi[a]) hi[a] = c;
        }
    }
    for (int a = 0; a < 3; a++)
        if (lo[a] > hi[a]) { lo[a] = 0.0f; hi[a] = 0.0f; }
    float margin[3];
    float mf = cons ? tri_qtri_mfrac(fmt) : 0.0f;
    for (int a = 0; a < 3; a++) {
        float ext = hi[a] - lo[a];
        float m = mf * (ext > 1e-20f ? ext : 1.0f);
        margin[a] = m;
    }
    /* 2. dilate (conservative): scale each triangle about its centroid by sigma
     *    (a homothety about an in-plane point - it grows the triangle WITHIN its
     *    own plane, so the decoded triangle contains the true one without
     *    tilting the plane, which would otherwise make grazing rays miss). */
    float M = margin[0] > margin[1] ? margin[0] : margin[1];
    if (margin[2] > M) M = margin[2];
    for (int k = 0; k < 4; k++) {
        if (prims[k] == LRT_TRI_NO_HIT) {
            for (int j = 0; j < 9; j++) work[k][j] = 0.0f;
            continue;
        }
        if (!cons) {
            for (int j = 0; j < 9; j++) work[k][j] = vtx[k][j];
            continue;
        }
        float cen[3];
        for (int a = 0; a < 3; a++)
            cen[a] = (vtx[k][a] + vtx[k][3 + a] + vtx[k][6 + a]) / 3.0f;
        float dmin = TRI_INF_F;
        for (int i = 0; i < 3; i++) {
            float d2 = 0.0f;
            for (int a = 0; a < 3; a++) {
                float d = vtx[k][i * 3 + a] - cen[a];
                d2 += d * d;
            }
            if (d2 < dmin) dmin = d2;
        }
        dmin = sqrtf(dmin);
        float sigma = 1.0f + M / (dmin > 1e-6f ? dmin : 1e-6f);
        if (sigma > 8.0f) sigma = 8.0f; /* clamp for slivers */
        for (int j = 0; j < 9; j++) {
            int a = j % 3;
            work[k][j] = cen[a] + sigma * (vtx[k][j] - cen[a]);
        }
    }
    /* 3. grid from (dilated) work verts. */
    float glo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
    float ghi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
    for (int k = 0; k < 4; k++) {
        if (prims[k] == LRT_TRI_NO_HIT) continue;
        for (int j = 0; j < 9; j++) {
            int a = j % 3;
            float c = work[k][j];
            if (c < glo[a]) glo[a] = c;
            if (c > ghi[a]) ghi[a] = c;
        }
    }
    for (int a = 0; a < 3; a++)
        if (glo[a] > ghi[a]) { glo[a] = 0.0f; ghi[a] = 0.0f; }
    float org[3], scale[3], half[3];
    for (int a = 0; a < 3; a++) {
        float ext = ghi[a] - glo[a];
        if (fmt == LRT_QTRI_FP4) {
            org[a] = 0.5f * (glo[a] + ghi[a]); /* center */
            half[a] = ext > 0.0f ? 0.5f * ext * (1.0f + 4e-7f) : 0.0f;
            scale[a] = half[a];
        } else if (fmt == LRT_QTRI_FP8) {
            org[a] = glo[a];
            scale[a] = ext > 0.0f ? ext * (1.0f + 4e-7f) : 0.0f; /* normalize to [0,1] */
            half[a] = 0.0f;
        } else { /* Q8, Q16 (Q16 grid is the scene grid; org/scale below unused) */
            org[a] = glo[a];
            scale[a] = ext > 0.0f ? (ext / 255.0f) * (1.0f + 4e-7f) : 0.0f;
            half[a] = 0.0f;
        }
    }
    /* 4. store grid + encode. */
    if (fmt == LRT_QTRI_Q16) {
        lrt_qtri16 *b = (lrt_qtri16 *)blkv;
        uint16_t *q[9] = {b->qv0x, b->qv0y, b->qv0z, b->qv1x, b->qv1y,
                          b->qv1z, b->qv2x, b->qv2y, b->qv2z};
        for (int k = 0; k < 4; k++) {
            for (int j = 0; j < 9; j++)
                q[j][k] = tri_qtri_enc(fmt, work[k][j], s->qgrid_org[j % 3],
                                       s->qgrid_scale[j % 3], 0.0f);
            b->prim_id[k] = prims[k];
        }
    } else if (fmt == LRT_QTRI_FP4) {
        lrt_qtri4 *b = (lrt_qtri4 *)blkv;
        for (int a = 0; a < 3; a++) { b->org[a] = org[a]; b->scale[a] = scale[a]; }
        memset(b->nib, 0, sizeof(b->nib));
        for (int k = 0; k < 4; k++) {
            for (int j = 0; j < 9; j++) {
                uint8_t code = (uint8_t)tri_qtri_enc(fmt, work[k][j], org[j % 3],
                                                     scale[j % 3], half[j % 3]);
                tri_nib_set(b->nib, j * 4 + k, code);
            }
            b->prim_id[k] = prims[k];
        }
    } else { /* Q8, FP8 */
        lrt_qtri8 *b = (lrt_qtri8 *)blkv;
        for (int a = 0; a < 3; a++) { b->org[a] = org[a]; b->scale[a] = scale[a]; }
        uint8_t *q[9] = {b->qv0x, b->qv0y, b->qv0z, b->qv1x, b->qv1y,
                         b->qv1z, b->qv2x, b->qv2y, b->qv2z};
        for (int k = 0; k < 4; k++) {
            for (int j = 0; j < 9; j++)
                q[j][k] = (uint8_t)tri_qtri_enc(fmt, work[k][j], org[j % 3],
                                                scale[j % 3], 0.0f);
            b->prim_id[k] = prims[k];
        }
    }
}

/* de Casteljau sub-cubic extraction (defined with the Bezier intersector). */
static void tri_bez_subcurve(const float cp[16], float a, float b,
                             float out[16]);

/* Emit the triangles of a binary leaf as SoA blocks of the scene's SIMD
 * width; returns a leaf ref. */
static uint32_t tri_emit_leaf(tri_collapse_ctx *cc, const tri_bnode *bn) {
    const tri_build_ctx *bc = cc->bc;
    lrt_tri_scene *s = cc->s;
    const uint32_t bw = (uint32_t)cc->width;
    uint32_t count = bn->count;
    uint32_t nblocks = (count + bw - 1u) / bw;
    if (s->block_count + nblocks > cc->block_cap || nblocks > 15u) {
        cc->failed = 1;
        return TRI_MAKE_LEAF_REF(0, 0);
    }
    uint32_t first_block = s->block_count;
    if (bc->subsegs) { /* capsule leaves */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_crv4 *blk = (lrt_crv4 *)(void *)tri_block_floats(
                s->blocks, s->block_count, cc->width);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_subseg *ss =
                        &bc->subsegs[bc->indices[bn->a + k]];
                    blk->p0x[lane] = ss->p0[0];
                    blk->p0y[lane] = ss->p0[1];
                    blk->p0z[lane] = ss->p0[2];
                    blk->dx[lane] = ss->p1[0] - ss->p0[0];
                    blk->dy[lane] = ss->p1[1] - ss->p0[1];
                    blk->dz[lane] = ss->p1[2] - ss->p0[2];
                    blk->rad[lane] = ss->r;
                    blk->u0[lane] = ss->u0;
                    blk->u1[lane] = ss->u1;
                    blk->prim[lane] = ss->prim;
                } else {
                    blk->p0x[lane] = blk->p0y[lane] = blk->p0z[lane] = 0.0f;
                    blk->dx[lane] = blk->dy[lane] = blk->dz[lane] = 0.0f;
                    blk->rad[lane] = 0.0f;
                    blk->u0[lane] = blk->u1[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_USER) { /* user-geometry leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_user4 *blk = (lrt_user4 *)(void *)tri_block_floats(
                s->blocks, s->block_count, cc->width);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    const float *bx = &bc->user_aabbs[(size_t)prim * 6];
                    blk->lo_x[lane] = bx[0];
                    blk->lo_y[lane] = bx[1];
                    blk->lo_z[lane] = bx[2];
                    blk->hi_x[lane] = bx[3];
                    blk->hi_y[lane] = bx[4];
                    blk->hi_z[lane] = bx[5];
                    blk->prim[lane] = prim;
                } else {
                    blk->lo_x[lane] = blk->lo_y[lane] = blk->lo_z[lane] =
                        TRI_INF_F;
                    blk->hi_x[lane] = blk->hi_y[lane] = blk->hi_z[lane] =
                        -TRI_INF_F;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_SPHERE) { /* analytic sphere leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_sph4 *blk = (lrt_sph4 *)(void *)tri_block_floats(
                s->blocks, s->block_count, cc->width);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    const float *sp = &bc->spheres[(size_t)prim * 4];
                    blk->cx[lane] = sp[0];
                    blk->cy[lane] = sp[1];
                    blk->cz[lane] = sp[2];
                    blk->r[lane] = sp[3];
                    blk->prim[lane] = prim;
                } else {
                    blk->cx[lane] = blk->cy[lane] = blk->cz[lane] = 0.0f;
                    blk->r[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_CUBICSPAN ||
        bc->emit_kind == TRI_PRIM_RLSHARED) { /* ids only (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            uint32_t *blk =
                (uint32_t *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                blk[lane] = k >= count ? LRT_TRI_NO_HIT
                            : bc->rlcsegs ? bc->rlcsegs[bc->indices[bn->a + k]].prim
                                          : bc->indices[bn->a + k];
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_RLCURVE) { /* round-linear curve leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_rlc4 *blk =
                (lrt_rlc4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_rlcseg *rs = &bc->rlcsegs[bc->indices[bn->a + k]];
                    blk->p0x[lane] = rs->p0[0];
                    blk->p0y[lane] = rs->p0[1];
                    blk->p0z[lane] = rs->p0[2];
                    blk->r0[lane] = rs->r0;
                    blk->p1x[lane] = rs->p1[0];
                    blk->p1y[lane] = rs->p1[1];
                    blk->p1z[lane] = rs->p1[2];
                    blk->r1[lane] = rs->r1;
                    blk->pLx[lane] = rs->pL[0];
                    blk->pLy[lane] = rs->pL[1];
                    blk->pLz[lane] = rs->pL[2];
                    blk->rL[lane] = rs->rL;
                    blk->pRx[lane] = rs->pR[0];
                    blk->pRy[lane] = rs->pR[1];
                    blk->pRz[lane] = rs->pR[2];
                    blk->rR[lane] = rs->rR;
                    blk->prim[lane] = rs->prim;
                } else {
                    blk->p0x[lane] = blk->p0y[lane] = blk->p0z[lane] = 0.0f;
                    blk->r0[lane] = 0.0f;
                    blk->p1x[lane] = blk->p1y[lane] = blk->p1z[lane] = 0.0f;
                    blk->r1[lane] = 0.0f;
                    blk->pLx[lane] = blk->pLy[lane] = blk->pLz[lane] = TRI_INF_F;
                    blk->rL[lane] = 0.0f;
                    blk->pRx[lane] = blk->pRy[lane] = blk->pRz[lane] = TRI_INF_F;
                    blk->rR[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_POINT) { /* point leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_point4 *blk = (lrt_point4 *)(void *)tri_block_floats(
                s->blocks, s->block_count, cc->width);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    blk->cx[lane] = bc->points_xyz[(size_t)prim * 3 + 0];
                    blk->cy[lane] = bc->points_xyz[(size_t)prim * 3 + 1];
                    blk->cz[lane] = bc->points_xyz[(size_t)prim * 3 + 2];
                    blk->r[lane] = bc->points_r[prim];
                    blk->ry[lane] = bc->points_ry ? bc->points_ry[prim]
                                                   : blk->r[lane];
                    blk->angle[lane] = bc->points_angle ? bc->points_angle[prim]
                                                         : 0.0f;
                    if (bc->points_n) {
                        blk->nx[lane] = bc->points_n[(size_t)prim * 3 + 0];
                        blk->ny[lane] = bc->points_n[(size_t)prim * 3 + 1];
                        blk->nz[lane] = bc->points_n[(size_t)prim * 3 + 2];
                    } else {
                        blk->nx[lane] = blk->ny[lane] = 0.0f;
                        blk->nz[lane] = 1.0f;
                    }
                    blk->prim[lane] = prim;
                } else {
                    blk->cx[lane] = blk->cy[lane] = blk->cz[lane] = 0.0f;
                    blk->r[lane] = 0.0f;
                    blk->ry[lane] = 0.0f;
                    blk->angle[lane] = 0.0f;
                    blk->nx[lane] = blk->ny[lane] = 0.0f;
                    blk->nz[lane] = 1.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_FLATCURVE) { /* flat (ribbon) curve leaves */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_flat4 *blk =
                (lrt_flat4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_rlcseg *rs = &bc->rlcsegs[bc->indices[bn->a + k]];
                    blk->p0x[lane] = rs->p0[0];
                    blk->p0y[lane] = rs->p0[1];
                    blk->p0z[lane] = rs->p0[2];
                    blk->r0[lane] = rs->r0;
                    blk->p1x[lane] = rs->p1[0];
                    blk->p1y[lane] = rs->p1[1];
                    blk->p1z[lane] = rs->p1[2];
                    blk->r1[lane] = rs->r1;
                    blk->prim[lane] = rs->prim;
                } else {
                    blk->p0x[lane] = blk->p0y[lane] = blk->p0z[lane] = 0.0f;
                    blk->r0[lane] = 0.0f;
                    blk->p1x[lane] = blk->p1y[lane] = blk->p1z[lane] = 0.0f;
                    blk->r1[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_RIBBON) { /* oriented quadratic ribbons */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_ribbon4 *blk =
                (lrt_ribbon4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_ribseg *rs = &bc->ribsegs[bc->indices[bn->a + k]];
                    TRI_SET_LANE3(blk, p0, lane, rs->p0);
                    TRI_SET_LANE3(blk, p1, lane, rs->p1);
                    TRI_SET_LANE3(blk, p2, lane, rs->p2);
                    TRI_SET_LANE3(blk, w0, lane, rs->w0);
                    TRI_SET_LANE3(blk, w1, lane, rs->w1);
                    blk->prim[lane] = rs->prim;
                } else {
                    TRI_SET_LANE3(blk, p0, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p1, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p2, lane, tri_zero3);
                    TRI_SET_LANE3(blk, w0, lane, tri_zero3);
                    TRI_SET_LANE3(blk, w1, lane, tri_zero3);
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_RFRIBBON) { /* ray-facing quadratic ribbons */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_rfribbon4 *blk =
                (lrt_rfribbon4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_rfribseg *rs = &bc->rfribsegs[bc->indices[bn->a + k]];
                    TRI_SET_LANE3(blk, p0, lane, rs->p0);
                    TRI_SET_LANE3(blk, p1, lane, rs->p1);
                    TRI_SET_LANE3(blk, p2, lane, rs->p2);
                    blk->r0[lane] = rs->r0;
                    blk->r1[lane] = rs->r1;
                    blk->prim[lane] = rs->prim;
                } else {
                    TRI_SET_LANE3(blk, p0, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p1, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p2, lane, tri_zero3);
                    blk->r0[lane] = blk->r1[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_RIBBON3) { /* oriented cubic ribbons */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_ribbon3_4 *blk =
                (lrt_ribbon3_4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    const tri_rib3seg *rs = &bc->rib3segs[bc->indices[bn->a + k]];
                    TRI_SET_LANE3(blk, p0, lane, rs->p0);
                    TRI_SET_LANE3(blk, p1, lane, rs->p1);
                    TRI_SET_LANE3(blk, p2, lane, rs->p2);
                    TRI_SET_LANE3(blk, p3, lane, rs->p3);
                    TRI_SET_LANE3(blk, w0, lane, rs->w0);
                    TRI_SET_LANE3(blk, w1, lane, rs->w1);
                    blk->prim[lane] = rs->prim;
                } else {
                    TRI_SET_LANE3(blk, p0, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p1, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p2, lane, tri_zero3);
                    TRI_SET_LANE3(blk, p3, lane, tri_zero3);
                    TRI_SET_LANE3(blk, w0, lane, tri_zero3);
                    TRI_SET_LANE3(blk, w1, lane, tri_zero3);
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_BEZCURVE) { /* round Bezier curve leaves */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_bez4 *blk =
                (lrt_bez4 *)tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                float v[16];
                uint32_t prim;
                if (k < count) {
                    uint32_t sub = bc->indices[bn->a + k];
                    uint32_t sp = bc->bez_split ? bc->bez_split : 1u;
                    uint32_t seg = sub / sp, kk = sub % sp;
                    /* materialize this leaf's sub-cubic from the original cubic
                     * (no pre-stored sub-CP array). */
                    tri_bez_subcurve(&bc->bez_cps[(size_t)seg * 16],
                                     (float)kk / (float)sp,
                                     (float)(kk + 1) / (float)sp, v);
                    prim = seg;
                } else {
                    prim = LRT_TRI_NO_HIT;
                    memset(v, 0, sizeof(v));
                }
                blk->b0x[lane] = v[0]; blk->b0y[lane] = v[1];
                blk->b0z[lane] = v[2]; blk->b0r[lane] = v[3];
                blk->b1x[lane] = v[4]; blk->b1y[lane] = v[5];
                blk->b1z[lane] = v[6]; blk->b1r[lane] = v[7];
                blk->b2x[lane] = v[8]; blk->b2y[lane] = v[9];
                blk->b2z[lane] = v[10]; blk->b2r[lane] = v[11];
                blk->b3x[lane] = v[12]; blk->b3y[lane] = v[13];
                blk->b3z[lane] = v[14]; blk->b3r[lane] = v[15];
                blk->prim[lane] = prim;
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_QUAD || bc->emit_kind == TRI_PRIM_TETRA ||
        bc->emit_kind == TRI_PRIM_BILINEAR) { /* 4-point leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_quad4 *blk = (lrt_quad4 *)tri_block_ptr(s->blocks,
                                                        s->block_count,
                                                        s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    const float *q = &bc->quads[(size_t)prim * 12];
                    blk->x0[lane] = q[0]; blk->y0[lane] = q[1]; blk->z0[lane] = q[2];
                    blk->x1[lane] = q[3]; blk->y1[lane] = q[4]; blk->z1[lane] = q[5];
                    blk->x2[lane] = q[6]; blk->y2[lane] = q[7]; blk->z2[lane] = q[8];
                    blk->x3[lane] = q[9]; blk->y3[lane] = q[10]; blk->z3[lane] = q[11];
                    blk->prim[lane] = prim;
                } else {
                    blk->x0[lane] = blk->y0[lane] = blk->z0[lane] = 0.0f;
                    blk->x1[lane] = blk->y1[lane] = blk->z1[lane] = 0.0f;
                    blk->x2[lane] = blk->y2[lane] = blk->z2[lane] = 0.0f;
                    blk->x3[lane] = blk->y3[lane] = blk->z3[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_BEZPATCH) { /* bicubic Bezier patch leaves */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_bezpatch4 *blk = (lrt_bezpatch4 *)tri_block_ptr(
                s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    const float *src = &bc->bezpatch_cps[(size_t)prim * 48];
                    for (int c = 0; c < 48; c++) blk->cp[c][lane] = src[c];
                    blk->prim[lane] = prim;
                } else {
                    for (int c = 0; c < 48; c++) blk->cp[c][lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_RBEZPATCH) { /* rational Bezier (NURBS) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_rbezpatch4 *blk = (lrt_rbezpatch4 *)tri_block_ptr(
                s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    const float *src = &bc->rbez_cps[(size_t)prim * 64];
                    const float *dm = &bc->rbez_dom[(size_t)prim * 4];
                    for (int c = 0; c < 64; c++) blk->cp[c][lane] = src[c];
                    for (int d = 0; d < 4; d++) blk->dom[d][lane] = dm[d];
                    blk->prim[lane] = prim;
                } else {
                    for (int c = 0; c < 64; c++) blk->cp[c][lane] = 0.0f;
                    blk->cp[3][lane] = 1.0f; /* nonzero w to avoid /0 in padding */
                    for (int d = 0; d < 4; d++) blk->dom[d][lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_SDF) { /* built-in implicit/SDF leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            lrt_sdf4 *blk = (lrt_sdf4 *)tri_block_ptr(s->blocks, s->block_count,
                                                      s->block_stride);
            s->block_count++;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    blk->cx[lane] = bc->sdf_centers[(size_t)prim * 3 + 0];
                    blk->cy[lane] = bc->sdf_centers[(size_t)prim * 3 + 1];
                    blk->cz[lane] = bc->sdf_centers[(size_t)prim * 3 + 2];
                    blk->brad[lane] = bc->sdf_brad[prim];
                    blk->type[lane] = bc->sdf_types[prim];
                    blk->p0[lane] = bc->sdf_params[(size_t)prim * 3 + 0];
                    blk->p1[lane] = bc->sdf_params[(size_t)prim * 3 + 1];
                    blk->p2[lane] = bc->sdf_params[(size_t)prim * 3 + 2];
                    blk->prim[lane] = prim;
                } else {
                    blk->cx[lane] = blk->cy[lane] = blk->cz[lane] = 0.0f;
                    blk->brad[lane] = 0.0f;
                    blk->type[lane] = 0u;
                    blk->p0[lane] = blk->p1[lane] = blk->p2[lane] = 0.0f;
                    blk->prim[lane] = LRT_TRI_NO_HIT;
                }
            }
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    if (bc->emit_kind == TRI_PRIM_QTRI) { /* quantized triangle leaves (BVH4) */
        for (uint32_t b = 0; b < nblocks; b++) {
            void *blk = tri_block_ptr(s->blocks, s->block_count, s->block_stride);
            s->block_count++;
            float vtx[4][9];
            uint32_t prims[4];
            for (uint32_t lane = 0; lane < 4u; lane++) {
                uint32_t k = b * 4u + lane;
                if (k < count) {
                    uint32_t prim = bc->indices[bn->a + k];
                    prims[lane] = prim;
                    float vbuf[9];
                    memcpy(vtx[lane],
                           tri_fetch9(bc->verts, bc->vidx, prim, vbuf),
                           9 * sizeof(float));
                } else {
                    prims[lane] = LRT_TRI_NO_HIT;
                    memset(vtx[lane], 0, 9 * sizeof(float));
                }
            }
            tri_qtri_emit_block(s, blk, vtx, prims);
        }
        cc->leaf_count++;
        cc->sah_leaf +=
            (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
            (double)count;
        return TRI_MAKE_LEAF_REF(first_block, nblocks);
    }
    for (uint32_t b = 0; b < nblocks; b++) {
        float *f = (float *)(void *)tri_block_floats(s->blocks, s->block_count,
                                                     cc->width);
        uint32_t *ids = (uint32_t *)(f + 9u * bw);
        s->block_count++;
        for (uint32_t lane = 0; lane < bw; lane++) {
            uint32_t k = b * bw + lane;
            if (k < count) {
                uint32_t prim = bc->indices[bn->a + k];
                float vbuf[9];
                const float *v = tri_fetch9(bc->verts, bc->vidx, prim, vbuf);
                f[0 * bw + lane] = v[0];
                f[1 * bw + lane] = v[1];
                f[2 * bw + lane] = v[2];
                f[3 * bw + lane] = v[3] - v[0];
                f[4 * bw + lane] = v[4] - v[1];
                f[5 * bw + lane] = v[5] - v[2];
                f[6 * bw + lane] = v[6] - v[0];
                f[7 * bw + lane] = v[7] - v[1];
                f[8 * bw + lane] = v[8] - v[2];
                ids[lane] = prim;
            } else {
                for (int arr = 0; arr < 9; arr++) f[(uint32_t)arr * bw + lane] = 0.0f;
                ids[lane] = LRT_TRI_NO_HIT;
            }
        }
    }
    cc->leaf_count++;
    cc->sah_leaf += (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area) *
                    (double)count;
    return TRI_MAKE_LEAF_REF(first_block, nblocks);
}

static uint32_t tri_collapse(tri_collapse_ctx *cc, uint32_t b_idx,
                             uint32_t depth);

/* Fill one wide-node slot from binary node m_idx. */
static void tri_fill_slot(tri_collapse_ctx *cc, uint32_t m_idx, uint32_t depth,
                          float *lo_x, float *lo_y, float *lo_z, float *hi_x,
                          float *hi_y, float *hi_z, uint32_t *child, int slot) {
    const tri_bnode *m = &cc->bc->bnodes[m_idx];
    lo_x[slot] = m->lo[0];
    lo_y[slot] = m->lo[1];
    lo_z[slot] = m->lo[2];
    hi_x[slot] = m->hi[0];
    hi_y[slot] = m->hi[1];
    hi_z[slot] = m->hi[2];
    child[slot] = tri_collapse(cc, m_idx, depth);
}

/* E4M3 conservative node-bound quantization (normalized [0,1]; lo down, hi up
 * so the decoded box contains the true one). */
static inline uint8_t tri_e4m3_q_lo(float v, float org, float ext) {
    if (ext <= 0.0f) return 0;
    float n = (v - org) / ext;
    if (n < 0.0f) n = 0.0f;
    if (n > 1.0f) n = 1.0f;
    uint8_t c = tri_e4m3_encode(n);
    while (c > 0 && tri_e4m3_decode(c) > n) c--;
    return c;
}
static inline uint8_t tri_e4m3_q_hi(float v, float org, float ext) {
    if (ext <= 0.0f) return 0;
    float n = (v - org) / ext;
    if (n < 0.0f) n = 0.0f;
    if (n > 1.0f) n = 1.0f;
    uint8_t c = tri_e4m3_encode(n);
    while (c < 0x7Eu && tri_e4m3_decode(c) < n) c++;
    return c;
}
/* 4-bit linear conservative quantization (org + q*scale, scale = ext/15). */
static inline uint8_t tri_q4_lo(float v, float org, float scale) {
    if (scale <= 0.0f) return 0;
    int q = (int)((v - org) / scale);
    if (q < 0) q = 0;
    if (q > 15) q = 15;
    while (q > 0 && org + (float)q * scale > v) q--;
    return (uint8_t)q;
}
static inline uint8_t tri_q4_hi(float v, float org, float scale) {
    if (scale <= 0.0f) return 0;
    int q = (int)((v - org) / scale) + 1;
    if (q < 0) q = 0;
    if (q > 15) q = 15;
    while (q < 15 && org + (float)q * scale < v) q++;
    return (uint8_t)q;
}
static inline void tri_q4_set(uint8_t packed[4], int child, uint8_t v) {
    uint8_t *b = &packed[child >> 1];
    if (child & 1)
        *b = (uint8_t)((*b & 0x0F) | (v << 4));
    else
        *b = (uint8_t)((*b & 0xF0) | (v & 0x0F));
}

/* Collapse the binary subtree at b_idx into a wide node (or leaf ref). */
static uint32_t tri_collapse(tri_collapse_ctx *cc, uint32_t b_idx,
                             uint32_t depth) {
    if (cc->failed) return 0;
    const tri_bnode *bn = &cc->bc->bnodes[b_idx];
    if (depth > cc->max_depth) cc->max_depth = depth;

    if (bn->count > 0) return tri_emit_leaf(cc, bn);

    /* Gather up to `width` binary children by repeatedly expanding the inner
     * member with the largest surface area. */
    uint32_t set[16]; /* up to BVH16 width */
    int n = 0;
    set[n++] = bn->a;
    set[n++] = bn->b;
    const int width = cc->width;
    while (n < width) {
        int expand = -1;
        float best_area = -1.0f;
        for (int i = 0; i < n; i++) {
            const tri_bnode *m = &cc->bc->bnodes[set[i]];
            if (m->count > 0) continue; /* leaf: cannot expand */
            float area = tri_surface_area(m->lo, m->hi);
            if (area > best_area) {
                best_area = area;
                expand = i;
            }
        }
        if (expand < 0) break;
        uint32_t inner = set[expand];
        const tri_bnode *m = &cc->bc->bnodes[inner];
        set[expand] = m->a;
        set[n++] = m->b;
    }

    lrt_tri_scene *s = cc->s;
    if (s->node_count >= cc->node_cap) {
        cc->failed = 1;
        return 0;
    }
    uint32_t node_idx = s->node_count++;
    cc->sah_inner += (double)(tri_surface_area(bn->lo, bn->hi) / cc->root_area);

    if (width == 4) {
        lrt_bvh4_node *w = &s->nodes4[node_idx];
        memset(w, 0, sizeof(*w));
        /* Empty slots: a degenerate point box at +INF. SIMD kernels also mask
         * lanes >= nchildren, so these values are only a second line of
         * defense (a min/max slab test would otherwise accept an inverted
         * lo > hi box after its min/max swap). */
        for (int i = 0; i < 4; i++) {
            w->lo_x[i] = w->lo_y[i] = w->lo_z[i] = TRI_INF_F;
            w->hi_x[i] = w->hi_y[i] = w->hi_z[i] = TRI_INF_F;
        }
        w->nchildren = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            /* w may move only if nodes4 reallocated; capacity is fixed. */
            tri_fill_slot(cc, set[i], depth + 1, s->nodes4[node_idx].lo_x,
                          s->nodes4[node_idx].lo_y, s->nodes4[node_idx].lo_z,
                          s->nodes4[node_idx].hi_x, s->nodes4[node_idx].hi_y,
                          s->nodes4[node_idx].hi_z, s->nodes4[node_idx].child,
                          i);
        }
        /* Per-octant approximate front-to-back slot order: sort children by
         * their center projected onto the octant's direction signs. */
        w = &s->nodes4[node_idx];
        for (int oct = 0; oct < 8; oct++) {
            float key[4];
            uint8_t order[4];
            for (int i = 0; i < n; i++) {
                float cx = 0.5f * (w->lo_x[i] + w->hi_x[i]);
                float cy = 0.5f * (w->lo_y[i] + w->hi_y[i]);
                float cz = 0.5f * (w->lo_z[i] + w->hi_z[i]);
                key[i] = (oct & 1 ? -cx : cx) + (oct & 2 ? -cy : cy) +
                         (oct & 4 ? -cz : cz);
                order[i] = (uint8_t)i;
            }
            for (int i = 1; i < n; i++) { /* nearest first */
                uint8_t oi = order[i];
                float ki = key[oi];
                int j = i;
                while (j > 0 && key[order[j - 1]] > ki) {
                    order[j] = order[j - 1];
                    j--;
                }
                order[j] = oi;
            }
            uint8_t p = 0;
            for (int i = 0; i < n; i++) p |= (uint8_t)(order[i] << (2 * i));
            for (int i = n; i < 4; i++) p |= (uint8_t)(i << (2 * i));
            w->perm[oct] = p;
        }
    } else if (cc->quantized && cc->qnode == 2) { /* 4-bit nodes */
        lrt_bvh8q4_node *w = &s->nodes8q4[node_idx];
        memset(w, 0, sizeof(*w));
        float scale[3];
        for (int a = 0; a < 3; a++) {
            w->org[a] = bn->lo[a];
            float ext = bn->hi[a] - bn->lo[a];
            scale[a] = ext > 0.0f ? (ext / 15.0f) * (1.0f + 4e-6f) : 0.0f;
            w->scale[a] = scale[a];
            for (int i = 0; i < 8; i++) {
                tri_q4_set(w->qlo[a], i, 15);
                tri_q4_set(w->qhi[a], i, 0);
            }
        }
        w->nchildren = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            const tri_bnode *m = &cc->bc->bnodes[set[i]];
            w = &s->nodes8q4[node_idx];
            for (int a = 0; a < 3; a++) {
                tri_q4_set(w->qlo[a], i, tri_q4_lo(m->lo[a], w->org[a], scale[a]));
                tri_q4_set(w->qhi[a], i, tri_q4_hi(m->hi[a], w->org[a], scale[a]));
            }
            uint32_t ref = tri_collapse(cc, set[i], depth + 1);
            s->nodes8q4[node_idx].child[i] = ref;
        }
    } else if (cc->quantized) { /* 8-bit linear (qnode 0) or E4M3 fp8 (qnode 1) */
        const int fp8 = (cc->qnode == 1);
        lrt_bvh8q_node *w = &s->nodes8q[node_idx];
        memset(w, 0, sizeof(*w));
        float scale[3], inv_scale[3];
        for (int a = 0; a < 3; a++) {
            w->org[a] = bn->lo[a];
            float ext = bn->hi[a] - bn->lo[a];
            /* fp8 stores the full extent; linear stores ext/255. The small
             * relative inflation keeps the decoded box >= the true one. */
            scale[a] = ext > 0.0f
                           ? (fp8 ? ext * (1.0f + 4e-7f)
                                  : (ext / 255.0f) * (1.0f + 4e-7f))
                           : 0.0f;
            inv_scale[a] = scale[a] > 0.0f ? 1.0f / scale[a] : 0.0f;
            w->scale[a] = scale[a];
        }
        for (int i = 0; i < 8; i++) { /* empty slots decode inverted */
            w->qlo_x[i] = w->qlo_y[i] = w->qlo_z[i] = 255;
            w->qhi_x[i] = w->qhi_y[i] = w->qhi_z[i] = 0;
        }
        w->nchildren = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            const tri_bnode *m = &cc->bc->bnodes[set[i]];
            w = &s->nodes8q[node_idx];
            uint8_t *ql[3] = {w->qlo_x, w->qlo_y, w->qlo_z};
            uint8_t *qh[3] = {w->qhi_x, w->qhi_y, w->qhi_z};
            for (int a = 0; a < 3; a++) {
                ql[a][i] = fp8 ? tri_e4m3_q_lo(m->lo[a], w->org[a], w->scale[a])
                               : tri_quantize_lo(m->lo[a], w->org[a], scale[a],
                                                 inv_scale[a]);
                qh[a][i] = fp8 ? tri_e4m3_q_hi(m->hi[a], w->org[a], w->scale[a])
                               : tri_quantize_hi(m->hi[a], w->org[a], scale[a],
                                                 inv_scale[a]);
            }
            uint32_t ref = tri_collapse(cc, set[i], depth + 1);
            s->nodes8q[node_idx].child[i] = ref;
        }
    } else if (width == 16) {
        lrt_bvh16_node *w = &s->nodes16[node_idx];
        memset(w, 0, sizeof(*w));
        for (int i = 0; i < 16; i++) {
            w->lo_x[i] = w->lo_y[i] = w->lo_z[i] = TRI_INF_F;
            w->hi_x[i] = w->hi_y[i] = w->hi_z[i] = TRI_INF_F;
        }
        w->nchildren = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            tri_fill_slot(cc, set[i], depth + 1, s->nodes16[node_idx].lo_x,
                          s->nodes16[node_idx].lo_y, s->nodes16[node_idx].lo_z,
                          s->nodes16[node_idx].hi_x, s->nodes16[node_idx].hi_y,
                          s->nodes16[node_idx].hi_z, s->nodes16[node_idx].child,
                          i);
        }
    } else {
        lrt_bvh8_node *w = &s->nodes8[node_idx];
        memset(w, 0, sizeof(*w));
        for (int i = 0; i < 8; i++) {
            w->lo_x[i] = w->lo_y[i] = w->lo_z[i] = TRI_INF_F;
            w->hi_x[i] = w->hi_y[i] = w->hi_z[i] = TRI_INF_F;
        }
        w->nchildren = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            tri_fill_slot(cc, set[i], depth + 1, s->nodes8[node_idx].lo_x,
                          s->nodes8[node_idx].lo_y, s->nodes8[node_idx].lo_z,
                          s->nodes8[node_idx].hi_x, s->nodes8[node_idx].hi_y,
                          s->nodes8[node_idx].hi_z, s->nodes8[node_idx].child,
                          i);
        }
    }
    return TRI_MAKE_NODE_REF(node_idx);
}

/* ------------------------------------------------------------------------- */
/* Ray setup shared by all kernels.                                          */
/* ------------------------------------------------------------------------- */

typedef struct tri_ray_ctx {
    float org[3];
    float dir[3];
    float invd[3]; /* infinite components replaced by clamped huge values */
    float oinv[3]; /* org * invd, clamped finite: slab planes become FMAs */
    float tmin;
    int octant; /* direction sign bits: 1=x neg, 2=y neg, 4=z neg */
#ifdef LRT_TRI_SLAB_ROBUST
    /* Slab-only reciprocal: +inf (not the 1e18 clamp) for d == +-0. A ray
     * parallel to a slab and lying exactly ON its plane then yields 0*inf = NaN
     * for that plane, which the operand order of the slab's min/max drops (see
     * TRI_SLAB_TN). With the clamp, 0*1e18 = 0 became a far bound t <= 0 and
     * the box was rejected (formal/LightRT/C/Proofs/SlabParallel.lean). */
    float sinv[3];
#endif
} tri_ray_ctx;

#ifdef LRT_TRI_EXACT_NEAREST
/* Pruning key for watertight scenes (formal: ExactPrune.woop_key_le_t). The
 * Woop leaf's t is a weighted mean of the vertex depths
 * z = fl(sz * fl(v[kz] - o[kz])) along the ray's dominant axis, so every
 * accepted triangle with its exact vertices in the node box has
 * t >= m - 16u M, m / M the min depth / max |depth| of the box's two kz faces
 * (rounding is monotone). The float key fl(m - fl(2^-19 M)) is below that
 * (key_le), so pushing max(key, tmin) satisfies Flat.run_root's C2 and the
 * traversal returns exactly the brute-force nearest t while still pruning by
 * the best hit. The box test itself runs against the fixed tmax (C1, as for
 * run_exact). Scenes without wbox_exact (MT leaves, SBVH, quantized nodes)
 * keep pushing tmin (no pruning). */
typedef struct tri_exn_ctx {
    int on, kz;
    float sz, oz;
} tri_exn_ctx;
static inline void tri_exn_setup(const lrt_tri_scene *s, const tri_ray_ctx *rc, tri_exn_ctx *x) {
    const float *d = rc->dir;
    float a0 = copysignf(d[0], 1.0f), a1 = copysignf(d[1], 1.0f), a2 = copysignf(d[2], 1.0f);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    x->kz = kz;
    x->sz = 1.0f / d[kz];
    x->oz = rc->org[kz];
    x->on = s->wbox_exact;
}
static inline float tri_exn_key(const tri_exn_ctx *x, float lo, float hi, float tmin) {
    if (!x->on) return tmin;
    float dl = lo - x->oz, dh = hi - x->oz;
    float za = x->sz * dl, zb = x->sz * dh;
    float m = za < zb ? za : zb;
    float aa = fabsf(za), ab = fabsf(zb);
    float M = aa > ab ? aa : ab;
    float key = m - 0x1p-19f * M; /* c = 32u, u = 2^-24 */
    return key > tmin ? key : tmin; /* NaN key: tmin (no pruning) */
}
#define TRI_EXN_KEY(x, lx, ly, lz, hx, hy, hz, i, tmin)                        \
    tri_exn_key((x), (x)->kz == 0 ? (lx)[i] : (x)->kz == 1 ? (ly)[i] : (lz)[i], \
                (x)->kz == 0 ? (hx)[i] : (x)->kz == 1 ? (hy)[i] : (hz)[i], (tmin))
#endif


/* Degenerate direction components get a finite huge inverse instead of inf.
 * 1e18 (not FLT_MAX) so that the quantized-node decode, which multiplies
 * invd by a node-local scale, cannot overflow to inf and produce 0 * inf
 * NaNs; |dir| < 1e-18 is treated as zero. */
#define TRI_INVD_MAX 1e18f

static inline void tri_ray_setup(const lrt_ray *ray, tri_ray_ctx *rc) {
    for (int k = 0; k < 3; k++) {
        rc->org[k] = ray->org[k];
        rc->dir[k] = ray->dir[k];
        float inv = 1.0f / ray->dir[k];
        if (!(inv >= -TRI_INVD_MAX && inv <= TRI_INVD_MAX)) {
            inv = copysignf(TRI_INVD_MAX, ray->dir[k] == 0.0f ? 1.0f : ray->dir[k]);
        }
        rc->invd[k] = inv;
        /* Clamped so that fmsub(bound, invd, oinv) can never see inf - inf:
         * bound*invd may overflow to +/-inf, but oinv stays finite. */
        float oi = ray->org[k] * inv;
        if (!(oi >= -1e37f && oi <= 1e37f)) oi = copysignf(1e37f, oi);
        rc->oinv[k] = oi;
    }
    rc->octant = (rc->invd[0] < 0.0f ? 1 : 0) | (rc->invd[1] < 0.0f ? 2 : 0) |
                 (rc->invd[2] < 0.0f ? 4 : 0);
    rc->tmin = ray->tmin;
#ifdef LRT_TRI_SLAB_ROBUST
    for (int k = 0; k < 3; k++)
        rc->sinv[k] = ray->dir[k] == 0.0f ? INFINITY : rc->invd[k];
#endif
}

typedef struct tri_stack_entry {
    uint32_t ref;
    float tnear;
} tri_stack_entry;

#if LRT_TRI_HAS_SSE4 || LRT_TRI_HAS_NEON || LRT_TRI_HAS_SVE
/* Prefetch the data a child ref will touch when popped: the bounds planes of
 * an inner node (2 lines for BVH4, 3 for BVH8), or the first triangle block
 * of a leaf. Incoherent rays make these fetches the critical path. */
static inline void tri_prefetch_ref(const lrt_tri_scene *s, uint32_t ref,
                                    int width) {
    (void)width;
    if (TRI_REF_IS_LEAF(ref)) {
#ifdef LRT_TRI_WATERTIGHT_TRI
        if (s->wblk) { /* the SIMD watertight leaf reads only the wblk block */
            const char *w = (const char *)&s->wblk[(size_t)TRI_REF_BLOCK(ref) * 10 * s->layout];
            TRI_PREFETCH_T0(w);
            TRI_PREFETCH_T0(w + 64);
            return;
        }
#endif
        const char *b = (const char *)tri_block_ptr(
            s->blocks, TRI_REF_BLOCK(ref), s->block_stride);
        TRI_PREFETCH_T0(b);
        TRI_PREFETCH_T0(b + 64);
        return;
    }
    if (s->qnode == 2) {
        const char *p = (const char *)&s->nodes8q4[TRI_REF_NODE(ref)];
        TRI_PREFETCH_T0(p);
        TRI_PREFETCH_T0(p + 64);
        return;
    }
    if (s->quantized) {
        const char *p = (const char *)&s->nodes8q[TRI_REF_NODE(ref)];
        TRI_PREFETCH_T0(p);
        TRI_PREFETCH_T0(p + 64);
        return;
    }
    const char *p = (width == 4) ? (const char *)&s->nodes4[TRI_REF_NODE(ref)]
                                 : (const char *)&s->nodes8[TRI_REF_NODE(ref)];
    TRI_PREFETCH_T0(p);
    TRI_PREFETCH_T0(p + 64);
    if (width == 8) {
        TRI_PREFETCH_T0(p + 128);
        TRI_PREFETCH_T0(p + 192); /* child refs */
    }
}
#endif

/* ------------------------------------------------------------------------- */
/* Scalar kernels (always compiled; fallback + correctness oracle).          */
/* ------------------------------------------------------------------------- */

static inline int tri_isect_det_parallel(float e1x, float e1y, float e1z,
                                         float e2x, float e2y, float e2z,
                                         float det) {
    float e1_len = sqrtf(e1x * e1x + e1y * e1y + e1z * e1z);
    float e2_len = sqrtf(e2x * e2x + e2y * e2y + e2z * e2z);
    float scale = e1_len + e2_len;
    /* The two clamps are tri_maxf(MIN, .) then tri_minf(MAX, .); expressed as
     * calls they stay bit-identical (including NaN asymmetry) and branch-free,
     * so c2lean translates this whole kernel and Ref.isectDetParallel refines
     * it with the existing callMin/callMax evaluation lemmas. */
    float rel_thresh = tri_maxf(TRI_ISECT_DET_EPS_MIN,
                                tri_minf(TRI_ISECT_DET_EPS_MAX,
                                         TRI_ISECT_DET_EPS_SCALE * scale * scale));
    return !(det <= -rel_thresh || det >= rel_thresh); /* NaN det: parallel */
}

#if LRT_TRI_HAS_SSE4
static inline __m128 tri_isect_det_parallel4(__m128 e1x, __m128 e1y, __m128 e1z,
                                             __m128 e2x, __m128 e2y, __m128 e2z,
                                             __m128 det) {
    const __m128 abs_mask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    __m128 e1_len2 = _mm_add_ps(_mm_mul_ps(e1x, e1x), _mm_mul_ps(e1y, e1y));
    __m128 e2_len2 = _mm_add_ps(_mm_mul_ps(e2x, e2x), _mm_mul_ps(e2y, e2y));
    e1_len2 = _mm_add_ps(e1_len2, _mm_mul_ps(e1z, e1z));
    e2_len2 = _mm_add_ps(e2_len2, _mm_mul_ps(e2z, e2z));
    __m128 e1_len = _mm_sqrt_ps(_mm_max_ps(e1_len2, _mm_set1_ps(0.0f)));
    __m128 e2_len = _mm_sqrt_ps(_mm_max_ps(e2_len2, _mm_set1_ps(0.0f)));
    __m128 scale = _mm_add_ps(e1_len, e2_len);
#ifdef LRT_TRI_BITEXACT /* scalar order + scalar predicate (NaN det valid) */
    (void)abs_mask;
    __m128 rel = _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_SCALE), scale), scale);
    rel = _mm_max_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_MIN), rel);
    rel = _mm_min_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_MAX), rel);
    __m128 par = _mm_and_ps(_mm_cmpgt_ps(det, _mm_sub_ps(_mm_setzero_ps(), rel)),
                            _mm_cmplt_ps(det, rel));
    return _mm_andnot_ps(par, _mm_castsi128_ps(_mm_set1_epi32(-1)));
#else
    __m128 rel = _mm_mul_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_SCALE),
                            _mm_mul_ps(scale, scale));
    rel = _mm_max_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_MIN), rel);
    rel = _mm_min_ps(_mm_set1_ps(TRI_ISECT_DET_EPS_MAX), rel);
    return _mm_cmpgt_ps(_mm_and_ps(det, abs_mask), rel);
#endif
}
#endif

#if LRT_TRI_HAS_AVX2
static inline __m256 tri_isect_det_parallel8(__m256 e1x, __m256 e1y, __m256 e1z,
                                             __m256 e2x, __m256 e2y, __m256 e2z,
                                             __m256 det) {
    const __m256 abs_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    __m256 e1_len2 = _mm256_add_ps(_mm256_mul_ps(e1x, e1x), _mm256_mul_ps(e1y, e1y));
    __m256 e2_len2 = _mm256_add_ps(_mm256_mul_ps(e2x, e2x), _mm256_mul_ps(e2y, e2y));
    e1_len2 = _mm256_add_ps(e1_len2, _mm256_mul_ps(e1z, e1z));
    e2_len2 = _mm256_add_ps(e2_len2, _mm256_mul_ps(e2z, e2z));
    __m256 e1_len = _mm256_sqrt_ps(_mm256_max_ps(e1_len2, _mm256_set1_ps(0.0f)));
    __m256 e2_len = _mm256_sqrt_ps(_mm256_max_ps(e2_len2, _mm256_set1_ps(0.0f)));
    __m256 scale = _mm256_add_ps(e1_len, e2_len);
#ifdef LRT_TRI_BITEXACT
    (void)abs_mask;
    __m256 rel = _mm256_mul_ps(_mm256_mul_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_SCALE), scale), scale);
    rel = _mm256_max_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_MIN), rel);
    rel = _mm256_min_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_MAX), rel);
    __m256 par = _mm256_and_ps(
        _mm256_cmp_ps(det, _mm256_sub_ps(_mm256_setzero_ps(), rel), _CMP_GT_OQ),
        _mm256_cmp_ps(det, rel, _CMP_LT_OQ));
    return _mm256_andnot_ps(par, _mm256_castsi256_ps(_mm256_set1_epi32(-1)));
#else
    __m256 rel = _mm256_mul_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_SCALE),
                               _mm256_mul_ps(scale, scale));
    rel = _mm256_max_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_MIN), rel);
    rel = _mm256_min_ps(_mm256_set1_ps(TRI_ISECT_DET_EPS_MAX), rel);
    return _mm256_cmp_ps(_mm256_and_ps(det, abs_mask),
                         rel, _CMP_GT_OQ);
#endif
}
#endif

/* Moller-Trumbore on one lane of a generic-width block (f = 9 float arrays of
 * `bw` lanes). Returns 1 on hit in (tmin, t_best). */
static inline int tri_isect_lane(const float *f, int bw, int lane,
                                 const tri_ray_ctx *rc, float t_best, float *t,
                                 float *u, float *v) {
    float e1x = f[3 * bw + lane], e1y = f[4 * bw + lane], e1z = f[5 * bw + lane];
    float e2x = f[6 * bw + lane], e2y = f[7 * bw + lane], e2z = f[8 * bw + lane];
    float px = rc->dir[1] * e2z - rc->dir[2] * e2y;
    float py = rc->dir[2] * e2x - rc->dir[0] * e2z;
    float pz = rc->dir[0] * e2y - rc->dir[1] * e2x;
    float det = e1x * px + e1y * py + e1z * pz;
    if (tri_isect_det_parallel(e1x, e1y, e1z, e2x, e2y, e2z, det)) return 0;
    float inv_det = 1.0f / det;
    float tvx = rc->org[0] - f[0 * bw + lane];
    float tvy = rc->org[1] - f[1 * bw + lane];
    float tvz = rc->org[2] - f[2 * bw + lane];
    float uu = (tvx * px + tvy * py + tvz * pz) * inv_det;
    /* Adjacent triangles independently round their stored edges and the
     * barycentric arithmetic. Permit a few fp32 ulps at shared edges so a
     * ray on the boundary cannot fall through both triangles. */
    const float edge_eps = 1.0e-6f;
    if (!(uu >= -edge_eps && uu <= 1.0f + edge_eps)) return 0;
    float qx = tvy * e1z - tvz * e1y;
    float qy = tvz * e1x - tvx * e1z;
    float qz = tvx * e1y - tvy * e1x;
    float vv = (rc->dir[0] * qx + rc->dir[1] * qy + rc->dir[2] * qz) * inv_det;
    if (!(vv >= -edge_eps && uu + vv <= 1.0f + edge_eps)) return 0;
    float tt = (e2x * qx + e2y * qy + e2z * qz) * inv_det;
    if (!(tt >= rc->tmin && tt < t_best)) return 0;
    *t = tt;
    *u = uu;
    *v = vv;
    return 1;
}

/* Ray vs capsule (segment p0 + d swept by radius r). Reports the nearest
 * t in [tmin, t_max) and the axial parameter s in [0,1]. Padding lanes have
 * r == 0 and never hit. */
static int tri_capsule_isect(float p0x, float p0y, float p0z, float dx,
                             float dy, float dz, float r,
                             const tri_ray_ctx *rc, float t_max, float *t_out,
                             float *s_out) {
    if (r <= 0.0f) return 0;
    float mx = rc->org[0] - p0x, my = rc->org[1] - p0y, mz = rc->org[2] - p0z;
    float ox = rc->dir[0], oy = rc->dir[1], oz = rc->dir[2];
    float dd = dx * dx + dy * dy + dz * dz;
    float best = t_max;
    float best_s = 0.0f;
    int hit = 0;

    if (dd > 1e-20f) {
        float inv_dd = 1.0f / dd;
        float nd = (ox * dx + oy * dy + oz * dz) * inv_dd;
        float md = (mx * dx + my * dy + mz * dz) * inv_dd;
        /* components of dir and m orthogonal to the axis */
        float ax = ox - dx * nd, ay = oy - dy * nd, az = oz - dz * nd;
        float bx = mx - dx * md, by = my - dy * md, bz = mz - dz * md;
        float A = ax * ax + ay * ay + az * az;
        float B = ax * bx + ay * by + az * bz;
        float C = bx * bx + by * by + bz * bz - r * r;
        if (A > TRI_ISECT_DET_EPS_MIN) {
            float disc = B * B - A * C;
            if (disc >= 0.0f) {
                float sq = sqrtf(disc);
                float inv_a = 1.0f / A;
                for (int k = 0; k < 2; k++) {
                    float t = (k == 0 ? (-B - sq) : (-B + sq)) * inv_a;
                    if (!(t >= rc->tmin && t < best)) continue;
                    float s = md + t * nd;
                    if (s >= 0.0f && s <= 1.0f) {
                        best = t;
                        best_s = s;
                        hit = 1;
                        break; /* roots are ordered */
                    }
                }
            }
        }
    }

    /* End-cap spheres at p0 (s=0) and p1 (s=1). */
    float a2 = ox * ox + oy * oy + oz * oz;
    if (a2 > 1e-20f) {
        for (int cap = 0; cap < 2; cap++) {
            float cx = cap ? mx - dx : mx;
            float cy = cap ? my - dy : my;
            float cz = cap ? mz - dz : mz;
            float b = cx * ox + cy * oy + cz * oz;
            float cc = cx * cx + cy * cy + cz * cz - r * r;
            float disc = b * b - a2 * cc;
            if (disc < 0.0f) continue;
            float t = (-b - sqrtf(disc)) / a2;
            if (t >= rc->tmin && t < best) {
                best = t;
                best_s = cap ? 1.0f : 0.0f;
                hit = 1;
            }
        }
    }

    if (hit) {
        *t_out = best;
        *s_out = best_s;
    }
    return hit;
}

/* One capsule leaf block, scalar lanes. Updates the best hit in place. */
static inline void tri_crv4_isect(const lrt_crv4 *blk, const tri_ray_ctx *rc,
                                  float *best_t, float *best_u,
                                  uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float t, s;
        if (tri_capsule_isect(blk->p0x[lane], blk->p0y[lane], blk->p0z[lane],
                              blk->dx[lane], blk->dy[lane], blk->dz[lane],
                              blk->rad[lane], rc, *best_t, &t, &s)) {
            *best_t = t;
            *best_u = blk->u0[lane] + s * (blk->u1[lane] - blk->u0[lane]);
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Round-linear curve (Embree round_linear_curve) intersection ---------- *
 * Scalar port of embree kernels/geometry/roundline_intersector.h: each segment
 * is a cone tangent to its two end spheres (varying radius r0->r1), CSG-clipped
 * at the joints against the strand neighbors so abutting segments do not double
 * up. A neighbor with px == +INF means "no neighbor" (strand start/end). */

#define TRI_RLC_ULP 1.1920929e-7f
#define TRI_RLC_MIN_A 1e-18f

/* c2lean-verified branch-free cores of the round-linear CSG cone tests. The
 * early-outs (infinite neighbor, start/end plane) stay in the callers; the
 * fp32 arithmetic below is translated and refined bit-for-bit. */
static inline float tri_rlc_plane_y_core(const float cp0[3], const float cp1[3],
                                         const float p[3]) {
    float dPx = cp1[0] - cp0[0], dPy = cp1[1] - cp0[1], dPz = cp1[2] - cp0[2];
    float p0px = p[0] - cp0[0], p0py = p[1] - cp0[1], p0pz = p[2] - cp0[2];
    return p0px * dPx + p0py * dPy + p0pz * dPz;
}

static inline int tri_rlc_cone_test_core(const float cp0[3], float cr0,
                                         const float cp1[3], float cr1,
                                         const float p[3]) {
    float dPx = cp1[0] - cp0[0], dPy = cp1[1] - cp0[1], dPz = cp1[2] - cp0[2];
    float dPdP = dPx * dPx + dPy * dPy + dPz * dPz;
    float dr = cr1 - cr0;
    float r0dr = cr0 * dr;
    float g = dPdP - dr * dr;
    float p0px = p[0] - cp0[0], p0py = p[1] - cp0[1], p0pz = p[2] - cp0[2];
    float y = p0px * dPx + p0py * dPy + p0pz * dPz;
    float p0p2 = p0px * p0px + p0py * p0py + p0pz * p0pz;
    return (p0p2 * g - y * y) < (dPdP * cr0 * cr0 + 2.0f * r0dr * y);
}

/* Is p inside the capped cone (cp0,cr0)->(cp1,cr1)? (ConeGeometry::isInsideCappedCone) */
static inline int tri_rlc_inside_capped_cone(const float cp0[3], float cr0,
                                             const float cp1[3], float cr1,
                                             const float p[3]) {
    if (!(cp1[0] < TRI_INF_F) || !(cp0[0] < TRI_INF_F)) return 0;
    float dPx = cp1[0] - cp0[0], dPy = cp1[1] - cp0[1], dPz = cp1[2] - cp0[2];
    float dPdP = dPx * dPx + dPy * dPy + dPz * dPz;
    float dr = cr1 - cr0;
    float r0dr = cr0 * dr;
    float y = tri_rlc_plane_y_core(cp0, cp1, p);
    if (!(y > -r0dr + TRI_RLC_ULP)) return 0; /* start plane */
    if (!(y < -cr1 * dr + dPdP)) return 0;     /* end plane */
    return tri_rlc_cone_test_core(cp0, cr0, cp1, cr1, p);
}

/* Does the neighbor cone's start plane clip away p? (ConeGeometry::isClippedByPlane) */
static inline int tri_rlc_clipped_by_plane(const float cp0[3], float cr0,
                                           const float cp1[3], float cr1,
                                           const float p[3]) {
    if (!(cp1[0] < TRI_INF_F) || !(cp0[0] < TRI_INF_F)) return 0;
    float r0dr = cr0 * (cr1 - cr0);
    float y = tri_rlc_plane_y_core(cp0, cp1, p);
    return y > -r0dr;
}

/* Closest round-linear curve hit for one segment. Returns 1 and fills t/u (u in
 * [0,1] along the segment, 0 at p0) when a hit lies in [rc->tmin, best_t). */
static int tri_rlc_isect_one(const tri_ray_ctx *rc, float best_t,
                             const float p0[3], float r0, const float p1[3],
                             float r1, const float pL[3], float rL,
                             const float pR[3], float rR, float *t_out,
                             float *u_out) {
    const float POS_INF = TRI_INF_F;
    const float NEG_INF = -TRI_INF_F;
    float dirx = rc->dir[0], diry = rc->dir[1], dirz = rc->dir[2];
    float dOdO = dirx * dirx + diry * diry + dirz * dirz;
    if (dOdO <= 0.0f) return 0;
    float rcp_dOdO = 1.0f / dOdO;

    /* re-center ray origin near the segment for numerical stability; the final
     * hit distance is dt + (t solved against the shifted origin). */
    float cx = 0.5f * (p0[0] + p1[0]);
    float cy = 0.5f * (p0[1] + p1[1]);
    float cz = 0.5f * (p0[2] + p1[2]);
    float dt = ((cx - rc->org[0]) * dirx + (cy - rc->org[1]) * diry +
                (cz - rc->org[2]) * dirz) * rcp_dOdO;
    float ox = rc->org[0] + dt * dirx;
    float oy = rc->org[1] + dt * diry;
    float oz = rc->org[2] + dt * dirz;

    float dPx = p1[0] - p0[0], dPy = p1[1] - p0[1], dPz = p1[2] - p0[2];
    float dPdP = dPx * dPx + dPy * dPy + dPz * dPz;
    float dr = r1 - r0;
    float r0dr = r0 * dr;
    float g = dPdP - dr * dr;
    float Ox = ox - p0[0], Oy = oy - p0[1], Oz = oz - p0[2];
    float OdP = Ox * dPx + Oy * dPy + Oz * dPz;
    float dOdP = dirx * dPx + diry * dPy + dirz * dPz;
    float yp = OdP + r0dr;

    /* cone hits (front/back), with the y in [0,g] clip planes */
    float t_cone_lo = POS_INF, t_cone_hi = NEG_INF;
    float y_cone_lo = 0.0f, y_cone_hi = 0.0f;
    int cone_valid = 0;
    {
        float OO = Ox * Ox + Oy * Oy + Oz * Oz;
        float OdO = dirx * Ox + diry * Oy + dirz * Oz;
        float A = g * dOdO - dOdP * dOdP;
        float B = 2.0f * (g * OdO - dOdP * yp);
        float C = g * OO - OdP * OdP - r0 * r0 * dPdP - 2.0f * r0dr * OdP;
        float D = B * B - 4.0f * A * C;
        if (D >= 0.0f && g > 0.0f && (A > TRI_RLC_MIN_A || A < -TRI_RLC_MIN_A)) {
            cone_valid = 1;
            float Q = sqrtf(D);
            float rcp_2A = 1.0f / (2.0f * A);
            float tf = (-B - Q) * rcp_2A;
            float yf = yp + tf * dOdP;
            if (yf > -TRI_RLC_ULP && yf <= g) { t_cone_lo = tf; y_cone_lo = yf; }
            float tb = (-B + Q) * rcp_2A;
            float yb = yp + tb * dOdP;
            if (yb > -TRI_RLC_ULP && yb <= g) { t_cone_hi = tb; y_cone_hi = yb; }
        }
    }
    /* a proper cone (g>0) that the ray misses also misses the inscribed spheres */
    if (!cone_valid && g > 0.0f) return 0;

    /* clip cone hits that fall inside a neighbor segment (joint CSG) */
    if (t_cone_lo != POS_INF) {
        float hp[3] = {ox + t_cone_lo * dirx, oy + t_cone_lo * diry,
                       oz + t_cone_lo * dirz};
        if (tri_rlc_inside_capped_cone(p0, r0, pL, rL, hp) ||
            tri_rlc_inside_capped_cone(p1, r1, pR, rR, hp))
            t_cone_lo = POS_INF;
    }
    if (t_cone_hi != NEG_INF) {
        float hp[3] = {ox + t_cone_hi * dirx, oy + t_cone_hi * diry,
                       oz + t_cone_hi * dirz};
        if (tri_rlc_inside_capped_cone(p0, r0, pL, rL, hp) ||
            tri_rlc_inside_capped_cone(p1, r1, pR, rR, hp))
            t_cone_hi = NEG_INF;
    }

    /* end sphere at p1 (its cap past y>g), clipped by the next segment's cone */
    float t_sph1_lo = POS_INF, t_sph1_hi = NEG_INF;
    {
        float O1x = ox - p1[0], O1y = oy - p1[1], O1z = oz - p1[2];
        float O1dO = O1x * dirx + O1y * diry + O1z * dirz;
        float O1O1 = O1x * O1x + O1y * O1y + O1z * O1z;
        float h2 = O1dO * O1dO - dOdO * (O1O1 - r1 * r1);
        if (h2 >= 0.0f) {
            float rhs = sqrtf(h2);
            float tf = (-O1dO - rhs) * rcp_dOdO;
            float hf[3] = {ox + tf * dirx, oy + tf * diry, oz + tf * dirz};
            if (yp + tf * dOdP > g &&
                !tri_rlc_clipped_by_plane(p1, r1, pR, rR, hf))
                t_sph1_lo = tf;
            float tb = (-O1dO + rhs) * rcp_dOdO;
            float hb[3] = {ox + tb * dirx, oy + tb * diry, oz + tb * dirz};
            if (yp + tb * dOdP > g &&
                !tri_rlc_clipped_by_plane(p1, r1, pR, rR, hb))
                t_sph1_hi = tb;
        }
    }

    /* begin sphere at p0, only at a strand start (no left neighbor) */
    float t_sph0_lo = POS_INF, t_sph0_hi = NEG_INF;
    if (!(pL[0] < TRI_INF_F)) {
        float O0x = ox - p0[0], O0y = oy - p0[1], O0z = oz - p0[2];
        float O0dO = O0x * dirx + O0y * diry + O0z * dirz;
        float O0O0 = O0x * O0x + O0y * O0y + O0z * O0z;
        float h2 = O0dO * O0dO - dOdO * (O0O0 - r0 * r0);
        if (h2 >= 0.0f) {
            float rhs = sqrtf(h2);
            float tf = (-O0dO - rhs) * rcp_dOdO;
            if (yp + tf * dOdP < 0.0f) t_sph0_lo = tf;
            float tb = (-O0dO + rhs) * rcp_dOdO;
            if (yp + tb * dOdP < 0.0f) t_sph0_hi = tb;
        }
    }

    /* CSG union: lower = nearest surface, upper = farthest */
    float t_sph_lo = tri_minf(t_sph0_lo, t_sph1_lo);
    float lo = tri_minf(t_cone_lo, t_sph_lo);
    float t_sph_hi = tri_maxf(t_sph0_hi, t_sph1_hi);
    float hi = tri_maxf(t_cone_hi, t_sph_hi);

    float tmin = rc->tmin;
    int lo_valid = (lo != POS_INF) && (dt + lo >= tmin) && (dt + lo < best_t);
    int hi_valid = (hi != NEG_INF) && (dt + hi >= tmin) && (dt + hi < best_t);
    if (!lo_valid && !hi_valid) return 0;

    float tloc = lo_valid ? lo : hi;
    float u;
    if (tloc == t_cone_lo || tloc == t_cone_hi) {
        float y = (tloc == t_cone_lo) ? y_cone_lo : y_cone_hi;
        u = g > 0.0f ? y / g : 0.0f;
        if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    } else if (tloc == t_sph0_lo || tloc == t_sph0_hi) {
        u = 0.0f;
    } else {
        u = 1.0f;
    }
    *t_out = dt + tloc;
    *u_out = u;
    return 1;
}

/* One round-linear leaf block (scalar lanes). Updates the best hit in place. */
static inline void tri_rlc4_isect(const lrt_rlc4 *blk, const tri_ray_ctx *rc,
                                  float *best_t, float *best_u,
                                  uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p0[3] = {blk->p0x[lane], blk->p0y[lane], blk->p0z[lane]};
        float p1[3] = {blk->p1x[lane], blk->p1y[lane], blk->p1z[lane]};
        float pL[3] = {blk->pLx[lane], blk->pLy[lane], blk->pLz[lane]};
        float pR[3] = {blk->pRx[lane], blk->pRy[lane], blk->pRz[lane]};
        float t, u;
        if (tri_rlc_isect_one(rc, *best_t, p0, blk->r0[lane], p1, blk->r1[lane],
                              pL, blk->rL[lane], pR, blk->rR[lane], &t, &u)) {
            *best_t = t;
            *best_u = u;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Round-linear segments of shared strand points ----------------------- */
static inline size_t tri_shared_words(uint32_t npts) { return ((size_t)npts + 31u) / 32u; }
static inline size_t tri_shared_blocks(uint32_t npts) { return ((size_t)npts + 511u) / 512u; }
static inline uint32_t tri_popcount32(uint32_t x) {
    x -= (x >> 1) & 0x55555555u;
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    return (((x + (x >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}
static inline int tri_shared_starts(const lrt_tri_scene *s, uint32_t point) {
    return (int)((s->line_start[point >> 5] >> (point & 31u)) & 1u);
}
/* Segment id of the segment that begins at a point: each strand before it used
 * one point more than it has segments. */
static uint32_t tri_shared_prim(const lrt_tri_scene *s, uint32_t point) {
    uint32_t n = s->line_rank[point >> 9];
    for (uint32_t w = (point >> 9) * 16u; w < point >> 5; w++)
        n += tri_popcount32(s->line_start[w]);
    n += tri_popcount32(s->line_start[point >> 5] & (0xFFFFFFFFu >> (31u - (point & 31u))));
    return point + 1u - n;
}
/* The other way round: tri_shared_prim never decreases, and the last point of a
 * strand gets the id of the next strand's first segment, so take the last point
 * with this id. */
static uint32_t tri_shared_point(const lrt_tri_scene *s, uint32_t prim) {
    uint32_t lo = prim, hi = s->line_npts - 1u;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo + 1u) / 2u;
        if (tri_shared_prim(s, mid) <= prim) lo = mid;
        else hi = mid - 1u;
    }
    return lo;
}

static inline void tri_shared4_isect(const lrt_tri_scene *s, const uint32_t *ids,
                                     const tri_ray_ctx *rc, float *best_t,
                                     float *best_u, uint32_t *best_prim) {
    for (int lane = 0; lane < 4 && ids[lane] != LRT_TRI_NO_HIT; lane++) {
        static const float none[4] = {TRI_INF_F, TRI_INF_F, TRI_INF_F, 0.0f};
        const uint32_t i = ids[lane];
        const float *p0 = &s->line_pts[(size_t)i * 4u], *p1 = p0 + 4;
        const float *l = tri_shared_starts(s, i) ? none : p0 - 4;
        const float *h = i + 2u >= s->line_npts || tri_shared_starts(s, i + 2u) ? none : p0 + 8;
        float t, u;
        if (tri_rlc_isect_one(rc, *best_t, p0, p0[3], p1, p1[3], l, l[3], h, h[3], &t, &u)) {
            *best_t = t;
            *best_u = u;
            *best_prim = i;
        }
    }
}

/* ---- Round cubic spans whose segments are made at render time ------------- *
 * cubic_first[span] = first control point | flags. Point k (0..n) of a span is
 * the basis-weighted sum of its four control points; segment k joins points k
 * and k + 1 and meets the segments before and after it as in a round-linear
 * strand, across spans too. */
#define TRI_CUBIC_CP_MASK 0x07FFFFFFu
#define TRI_CUBIC_BASIS_SHIFT 27
#define TRI_CUBIC_START 0x20000000u
#define TRI_CUBIC_END 0x40000000u

static inline void tri_cubic_point(const lrt_tri_scene *s, uint32_t span,
                                   uint32_t k, float q[4]) {
    const uint32_t f = s->cubic_first[span];
    const float *c = &s->cubic_cps[(size_t)(f & TRI_CUBIC_CP_MASK) * 4u];
    const uint32_t basis = (f >> TRI_CUBIC_BASIS_SHIFT) & 3u;
    const float *w = &s->cubic_w[((size_t)basis * (s->cubic_n + 1u) + k) * 4u];
#if LRT_TRI_HAS_SSE4
    __m128 p = _mm_mul_ps(_mm_set1_ps(w[0]), _mm_loadu_ps(c));
    p = _mm_add_ps(p, _mm_mul_ps(_mm_set1_ps(w[1]), _mm_loadu_ps(c + 4)));
    p = _mm_add_ps(p, _mm_mul_ps(_mm_set1_ps(w[2]), _mm_loadu_ps(c + 8)));
    p = _mm_add_ps(p, _mm_mul_ps(_mm_set1_ps(w[3]), _mm_loadu_ps(c + 12)));
    _mm_storeu_ps(q, p);
#else
    for (int a = 0; a < 4; a++)
        q[a] = w[0] * c[a] + w[1] * c[4 + a] + w[2] * c[8 + a] + w[3] * c[12 + a];
#endif
    if (s->cubic_rad) {
        const float t = (float)k / (float)s->cubic_n;
        q[3] = s->cubic_rad[(size_t)span * 2u] * (1.0f - t) +
               s->cubic_rad[(size_t)span * 2u + 1u] * t;
    }
    if (!(q[3] > s->cubic_min_r)) q[3] = s->cubic_min_r;
}

/* The point before a span's first one / after its last one; x = +INF at the
 * end of a strand. */
static inline void tri_cubic_before(const lrt_tri_scene *s, uint32_t span, float q[4]) {
    if (s->cubic_first[span] & TRI_CUBIC_START) {
        q[0] = q[1] = q[2] = TRI_INF_F;
        q[3] = 0.0f;
    } else {
        tri_cubic_point(s, span - 1u, s->cubic_n - 1u, q);
    }
}
static inline void tri_cubic_after(const lrt_tri_scene *s, uint32_t span, float q[4]) {
    if (s->cubic_first[span] & TRI_CUBIC_END) {
        q[0] = q[1] = q[2] = TRI_INF_F;
        q[3] = 0.0f;
    } else {
        tri_cubic_point(s, span + 1u, 1u, q);
    }
}

/* Point k of a span, or its strand's point before (k = -1) or after (k = n + 1). */
static inline void tri_cubic_strand_point(const lrt_tri_scene *s, uint32_t span,
                                          int64_t k, float q[4]) {
    if (k < 0) tri_cubic_before(s, span, q);
    else if (k > (int64_t)s->cubic_n) tri_cubic_after(s, span, q);
    else tri_cubic_point(s, span, (uint32_t)k, q);
}

/* Which segments of a span can a ray reach? Seen along the ray the curve is
 * planar and the ray is the origin: a segment is out of reach when its box or
 * its line stays further away than its radius. The test only skips work, so it
 * errs towards keeping a segment. The reach is the largest radius plus
 *   0.002 x the span's extent: tri_rlc_isect decides on a discriminant whose
 *     rounding moves the silhouette by up to a few 1e-7 L^2 / r, and
 *   4e-6 x the coordinates, for the rounding of both computations.
 * All comparisons are written so that a NaN keeps the segment. */
typedef struct tri_cubic_ray {
    float org[3];
    float u[3], v[3], w[3]; /* across the ray (unit), and along it (in t) */
    float org_l1, rcp_len;
    int ready; /* set up at the first curve leaf */
} tri_cubic_ray;

static void tri_cubic_ray_setup(const tri_ray_ctx *rc, tri_cubic_ray *cr) {
    const float *d = rc->dir;
    const float dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    const float rl = 1.0f / sqrtf(dd);
    const float n[3] = {d[0] * rl, d[1] * rl, d[2] * rl};
    /* u = the axis least along the ray, made orthogonal */
    int m = 0;
    for (int a = 1; a < 3; a++)
        if (fabsf(n[a]) < fabsf(n[m])) m = a;
    float u[3] = {-n[0] * n[m], -n[1] * n[m], -n[2] * n[m]};
    u[m] += 1.0f;
    const float ul = 1.0f / sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    for (int a = 0; a < 3; a++) {
        cr->org[a] = rc->org[a];
        cr->u[a] = u[a] * ul;
        cr->w[a] = n[a] * rl;
    }
    cr->v[0] = n[1] * cr->u[2] - n[2] * cr->u[1];
    cr->v[1] = n[2] * cr->u[0] - n[0] * cr->u[2];
    cr->v[2] = n[0] * cr->u[1] - n[1] * cr->u[0];
    cr->org_l1 = fabsf(rc->org[0]) + fabsf(rc->org[1]) + fabsf(rc->org[2]);
    cr->rcp_len = rl;
    cr->ready = 1;
}

#define TRI_CUBIC_GROUP 32u /* segments per mask */
/* Weights again as one row per control point, padded for 4-wide loads. */
static inline size_t tri_cubic_row(uint32_t n) { return (((size_t)n + 1u + 3u) & ~(size_t)3u) + 4u; }
static inline size_t tri_cubic_w_floats(uint32_t n) {
    return ((size_t)n + 1u) * 12u + tri_cubic_row(n) * 12u;
}

/* The span seen along the ray; 0 if no segment can be hit in [tmin, best_t). */
typedef struct tri_cubic_view {
    float u[4], v[4], reach;
    const float *rows; /* 4 rows of weights */
} tri_cubic_view;

static inline int tri_cubic_view_span(const lrt_tri_scene *s, uint32_t span,
                                      const tri_cubic_ray *cr, float tmin,
                                      float best_t, float extra,
                                      tri_cubic_view *cv) {
    const uint32_t f = s->cubic_first[span];
    const float *c = &s->cubic_cps[(size_t)(f & TRI_CUBIC_CP_MASK) * 4u];
    const uint32_t basis = (f >> TRI_CUBIC_BASIS_SHIFT) & 3u, n = s->cubic_n;
    float lo[3], hi[3], rad;
#if LRT_TRI_HAS_SSE4
    __m128 x = _mm_loadu_ps(c), y = _mm_loadu_ps(c + 4), z = _mm_loadu_ps(c + 8),
           q = _mm_loadu_ps(c + 12);
    _MM_TRANSPOSE4_PS(x, y, z, q);
    x = _mm_sub_ps(x, _mm_set1_ps(cr->org[0]));
    y = _mm_sub_ps(y, _mm_set1_ps(cr->org[1]));
    z = _mm_sub_ps(z, _mm_set1_ps(cr->org[2]));
    __m128 o[4];
    const float *ax[3] = {cr->u, cr->v, cr->w};
    for (int a = 0; a < 3; a++)
        o[a] = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(ax[a][0])),
                                     _mm_mul_ps(y, _mm_set1_ps(ax[a][1]))),
                          _mm_mul_ps(z, _mm_set1_ps(ax[a][2])));
    o[3] = _mm_and_ps(q, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    _mm_storeu_ps(cv->u, o[0]);
    _mm_storeu_ps(cv->v, o[1]);
    _MM_TRANSPOSE4_PS(o[0], o[1], o[2], o[3]);
    _Alignas(16) float l4[4], h4[4];
    _mm_store_ps(l4, _mm_min_ps(_mm_min_ps(o[0], o[1]), _mm_min_ps(o[2], o[3])));
    _mm_store_ps(h4, _mm_max_ps(_mm_max_ps(o[0], o[1]), _mm_max_ps(o[2], o[3])));
    for (int a = 0; a < 3; a++) { lo[a] = l4[a]; hi[a] = h4[a]; }
    rad = h4[3];
#else
    rad = 0.0f;
    for (int i = 0; i < 4; i++) {
        const float d[3] = {c[i * 4] - cr->org[0], c[i * 4 + 1] - cr->org[1],
                            c[i * 4 + 2] - cr->org[2]};
        const float o[3] = {d[0] * cr->u[0] + d[1] * cr->u[1] + d[2] * cr->u[2],
                            d[0] * cr->v[0] + d[1] * cr->v[1] + d[2] * cr->v[2],
                            d[0] * cr->w[0] + d[1] * cr->w[1] + d[2] * cr->w[2]};
        cv->u[i] = o[0];
        cv->v[i] = o[1];
        for (int a = 0; a < 3; a++) {
            lo[a] = i ? tri_minf(lo[a], o[a]) : o[a];
            hi[a] = i ? tri_maxf(hi[a], o[a]) : o[a];
        }
        rad = tri_maxf(rad, fabsf(c[i * 4 + 3]));
    }
#endif
    if (s->cubic_rad)
        rad = tri_maxf(fabsf(s->cubic_rad[(size_t)span * 2u]),
                       fabsf(s->cubic_rad[(size_t)span * 2u + 1u]));
    else
        rad *= 1.25f; /* Catmull-Rom weights: absolute sum at most 1.25 */
    rad = tri_maxf(rad, s->cubic_min_r);
    const float eu = hi[0] - lo[0], ev = hi[1] - lo[1], ew = hi[2] - lo[2];
    const float len = tri_maxf(fabsf(lo[2]), fabsf(hi[2])) + ew;
    const float dd = 1.0f / cr->rcp_len; /* t to distance */
    cv->reach = 1.001f * rad + 0.002f * (eu + ev + ew * dd) +
                4e-6f * (cr->org_l1 + len * dd + fabsf(lo[0]) + fabsf(lo[1]) + eu + ev);
    if (extra > 0.0f) cv->reach += extra; /* half width of a ray footprint */
    /* Catmull-Rom leaves the hull by at most 1/8 of its extent. */
    const float x8 = basis == (uint32_t)LRT_CUBIC_CATMULL_ROM ? 0.126f : 0.0f;
    const float g = cv->reach;
    if (lo[0] - x8 * eu > g || hi[0] + x8 * eu < -g || lo[1] - x8 * ev > g ||
        hi[1] + x8 * ev < -g || lo[2] - x8 * ew - g * cr->rcp_len > best_t ||
        hi[2] + x8 * ew + g * cr->rcp_len < tmin)
        return 0;
    /* The same test in a box turned along the span: a diagonal strand fills
     * little of the box above. Not normalised: both sides are scaled by |c|. */
    {
        const float cx = cv->u[3] - cv->u[0], cy = cv->v[3] - cv->v[0];
        const float gc = 1.0001f * g * sqrtf(cx * cx + cy * cy);
        float dl = 0.0f, dh = 0.0f, ll = 0.0f, lh = 0.0f;
        for (int i = 0; i < 4; i++) {
            const float d = cv->u[i] * cy - cv->v[i] * cx, l = cv->u[i] * cx + cv->v[i] * cy;
            dl = i ? tri_minf(dl, d) : d;
            dh = i ? tri_maxf(dh, d) : d;
            ll = i ? tri_minf(ll, l) : l;
            lh = i ? tri_maxf(lh, l) : l;
        }
        const float xd = x8 * (dh - dl), xl = x8 * (lh - ll);
        if (dl - xd > gc || dh + xd < -gc || ll - xl > gc || lh + xl < -gc) return 0;
    }
    cv->rows = s->cubic_w + ((size_t)n + 1u) * 12u + (size_t)basis * 4u * tri_cubic_row(n);
    return 1;
}

/* Bit i: segment g + i of the span may be hit. */
static inline uint32_t tri_cubic_reach(const tri_cubic_view *cv, uint32_t n,
                                       uint32_t g) {
    const uint32_t cnt = n - g < TRI_CUBIC_GROUP ? n - g : TRI_CUBIC_GROUP;
    const size_t row = tri_cubic_row(n);
    const float *w0 = cv->rows + g, *w1 = w0 + row, *w2 = w1 + row, *w3 = w2 + row;
    float pu[TRI_CUBIC_GROUP + 4u], pv[TRI_CUBIC_GROUP + 4u];
    uint32_t mask = 0;
#if LRT_TRI_HAS_SSE4
    const __m128 u0 = _mm_set1_ps(cv->u[0]), u1 = _mm_set1_ps(cv->u[1]),
                 u2 = _mm_set1_ps(cv->u[2]), u3 = _mm_set1_ps(cv->u[3]),
                 v0 = _mm_set1_ps(cv->v[0]), v1 = _mm_set1_ps(cv->v[1]),
                 v2 = _mm_set1_ps(cv->v[2]), v3 = _mm_set1_ps(cv->v[3]);
    for (uint32_t k = 0; k < cnt + 4u; k += 4u) {
        const __m128 a = _mm_loadu_ps(w0 + k), b = _mm_loadu_ps(w1 + k),
                     c = _mm_loadu_ps(w2 + k), d = _mm_loadu_ps(w3 + k);
        _mm_storeu_ps(pu + k, _mm_add_ps(_mm_add_ps(_mm_mul_ps(a, u0), _mm_mul_ps(b, u1)),
                                         _mm_add_ps(_mm_mul_ps(c, u2), _mm_mul_ps(d, u3))));
        _mm_storeu_ps(pv + k, _mm_add_ps(_mm_add_ps(_mm_mul_ps(a, v0), _mm_mul_ps(b, v1)),
                                         _mm_add_ps(_mm_mul_ps(c, v2), _mm_mul_ps(d, v3))));
    }
    const __m128 R = _mm_set1_ps(cv->reach), NR = _mm_set1_ps(-cv->reach),
                 RR = _mm_mul_ps(R, R);
    for (uint32_t k = 0; k < cnt; k += 4u) {
        const __m128 a = _mm_loadu_ps(pu + k), c = _mm_loadu_ps(pv + k),
                     b = _mm_loadu_ps(pu + k + 1u), d = _mm_loadu_ps(pv + k + 1u);
        const __m128 du = _mm_sub_ps(b, a), dv = _mm_sub_ps(d, c);
        const __m128 cr = _mm_sub_ps(_mm_mul_ps(a, dv), _mm_mul_ps(c, du));
        __m128 out = _mm_or_ps(_mm_cmpgt_ps(_mm_min_ps(a, b), R),
                               _mm_cmplt_ps(_mm_max_ps(a, b), NR));
        out = _mm_or_ps(out, _mm_or_ps(_mm_cmpgt_ps(_mm_min_ps(c, d), R),
                                       _mm_cmplt_ps(_mm_max_ps(c, d), NR)));
        out = _mm_or_ps(out, _mm_cmpgt_ps(
                                 _mm_mul_ps(cr, cr),
                                 _mm_mul_ps(RR, _mm_add_ps(_mm_mul_ps(du, du),
                                                           _mm_mul_ps(dv, dv)))));
        mask |= (uint32_t)(_mm_movemask_ps(out) ^ 15) << k;
    }
#else
    for (uint32_t k = 0; k <= cnt; k++) {
        pu[k] = w0[k] * cv->u[0] + w1[k] * cv->u[1] + w2[k] * cv->u[2] + w3[k] * cv->u[3];
        pv[k] = w0[k] * cv->v[0] + w1[k] * cv->v[1] + w2[k] * cv->v[2] + w3[k] * cv->v[3];
    }
    const float R = cv->reach;
    for (uint32_t k = 0; k < cnt; k++) {
        const float a = pu[k], b = pu[k + 1u], c = pv[k], d = pv[k + 1u];
        const float du = b - a, dv = d - c, cr = a * dv - c * du;
        const int out = (a > R && b > R) || (a < -R && b < -R) || (c > R && d > R) ||
                        (c < -R && d < -R) || cr * cr > R * R * (du * du + dv * dv);
        mask |= (uint32_t)!out << k;
    }
#endif
    return cnt < 32u ? mask & ((1u << cnt) - 1u) : mask;
}

static inline void tri_cubic_leaf_isect(const lrt_tri_scene *s, const uint32_t *ids,
                                        uint32_t nblk, const tri_ray_ctx *rc,
                                        const tri_cubic_ray *cr, float *best_t,
                                        float *best_u, uint32_t *best_prim) {
    const uint32_t n = s->cubic_n;
    tri_cubic_view cv;
    for (uint32_t i = 0; i < nblk * 4u; i++) {
        if (ids[i] == LRT_TRI_NO_HIT ||
            !tri_cubic_view_span(s, ids[i], cr, rc->tmin, *best_t, 0.0f, &cv))
            continue;
        for (uint32_t g = 0; g < n; g += TRI_CUBIC_GROUP)
            for (uint32_t m = tri_cubic_reach(&cv, n, g); m; m &= m - 1u) {
                const uint32_t k = g + (uint32_t)lrt_ctz(m);
                float q[4][4], t, u;
                for (int a = 0; a < 4; a++)
                    tri_cubic_strand_point(s, ids[i], (int64_t)k + a - 1, q[a]);
                if (tri_rlc_isect_one(rc, *best_t, q[1], q[1][3], q[2], q[2][3], q[0],
                                      q[0][3], q[3], q[3][3], &t, &u)) {
                    *best_t = t;
                    *best_u = u;
                    *best_prim = ids[i] * n + k;
                }
            }
    }
}

/* ---- Point primitives: sphere / ray-facing disc / oriented disc ---------- *
 * Direct port of embree's sphere_intersector.h + disc_intersector.h. */
/* c2lean-verified cores of the disc branches of tri_point_isect_one. */
static inline float tri_point_oriented_core(const float org[3], const float dir[3],
                                            float cx, float cy, float cz,
                                            float nx, float ny, float nz) {
    float c0x = cx - org[0], c0y = cy - org[1], c0z = cz - org[2];
    float divisor = dir[0] * nx + dir[1] * ny + dir[2] * nz;
    return (c0x * nx + c0y * ny + c0z * nz) / divisor;
}

static inline float tri_point_raydisc_core(const float org[3], const float dir[3],
                                           float cx, float cy, float cz) {
    float dx = dir[0], dy = dir[1], dz = dir[2];
    float dOdO = dx * dx + dy * dy + dz * dz;
    float c0x = cx - org[0], c0y = cy - org[1], c0z = cz - org[2];
    float rd2 = 1.0f / dOdO;
    return (c0x * dx + c0y * dy + c0z * dz) * rd2;
}

static int tri_point_isect_one(const tri_ray_ctx *rc, float best_t, float cx,
                               float cy, float cz, float r, float nx, float ny,
                               float nz, float ry, float angle, int point_type,
                               float *t_out,
                               float *u_out) {
    float dx = rc->dir[0], dy = rc->dir[1], dz = rc->dir[2];
    float dOdO = dx * dx + dy * dy + dz * dz;
    if (dOdO <= 0.0f) return 0;
    float c0x = cx - rc->org[0], c0y = cy - rc->org[1], c0z = cz - rc->org[2];
    float tmin = rc->tmin;

    if (point_type == TRI_POINT_ELLIPSE) {
        float nl = sqrtf(nx * nx + ny * ny + nz * nz);
        if (nl <= 1.0e-20f || r <= 0.0f || ry <= 0.0f) return 0;
        nx /= nl; ny /= nl; nz /= nl;
        float ax = fabsf(ny) < 0.9f ? 0.0f : 1.0f;
        float ay = fabsf(ny) < 0.9f ? 1.0f : 0.0f;
        float az = 0.0f;
        float ux = ay * nz - az * ny, uy = az * nx - ax * nz,
              uz = ax * ny - ay * nx;
        float ul = sqrtf(ux * ux + uy * uy + uz * uz);
        if (ul <= 1.0e-20f) return 0;
        ux /= ul; uy /= ul; uz /= ul;
        float vx = ny * uz - nz * uy, vy = nz * ux - nx * uz,
              vz = nx * uy - ny * ux;
        if (angle != 0.0f) {
            float ca = cosf(angle), sa = sinf(angle);
            float tx = ux * ca + vx * sa, ty = uy * ca + vy * sa,
                  tz = uz * ca + vz * sa;
            vx = -ux * sa + vx * ca; vy = -uy * sa + vy * ca;
            vz = -uz * sa + vz * ca;
            ux = tx; uy = ty; uz = tz;
        }
        float divisor = dx * nx + dy * ny + dz * nz;
        if (fabsf(divisor) <= 1.0e-20f) return 0;
        float t = (c0x * nx + c0y * ny + c0z * nz) / divisor;
        if (!(t >= tmin && t < best_t)) return 0;
        float hx = rc->org[0] + t * dx - cx, hy = rc->org[1] + t * dy - cy,
              hz = rc->org[2] + t * dz - cz;
        float pu = (hx * ux + hy * uy + hz * uz) / r;
        float pv = (hx * vx + hy * vy + hz * vz) / ry;
        if (pu * pu + pv * pv >= 1.0f) return 0;
        *t_out = t;
        *u_out = 0.5f + 0.5f * pu;
        return 1;
    }
    if (point_type == TRI_POINT_ORIENTED_DISC) {
        float divisor = dx * nx + dy * ny + dz * nz;
        if (divisor == 0.0f) return 0; /* ray parallel to disc plane */
        float t = (c0x * nx + c0y * ny + c0z * nz) / divisor;
        if (!(t >= tmin && t < best_t)) return 0;
        float hx = rc->org[0] + t * dx - cx, hy = rc->org[1] + t * dy - cy,
              hz = rc->org[2] + t * dz - cz;
        if (hx * hx + hy * hy + hz * hz >= r * r) return 0;
        *t_out = t;
        *u_out = 0.0f;
        return 1;
    }

    float rd2 = 1.0f / dOdO;
    float projC0 = (c0x * dx + c0y * dy + c0z * dz) * rd2;
    float perpx = c0x - projC0 * dx, perpy = c0y - projC0 * dy,
          perpz = c0z - projC0 * dz;
    float l2 = perpx * perpx + perpy * perpy + perpz * perpz;
    float r2 = r * r;
    if (l2 > r2) return 0;

    if (point_type == TRI_POINT_DISC) { /* ray-facing disc */
        if (!(projC0 >= tmin && projC0 < best_t)) return 0;
        *t_out = projC0;
        *u_out = 0.0f;
        return 1;
    }

    /* sphere: nearest root in [tmin, best_t) */
    float td = sqrtf((r2 - l2) * rd2);
    float t_front = projC0 - td;
    if (t_front >= tmin && t_front < best_t) {
        *t_out = t_front;
        *u_out = 0.0f;
        return 1;
    }
    float t_back = projC0 + td;
    if (t_back >= tmin && t_back < best_t) {
        *t_out = t_back;
        *u_out = 0.0f;
        return 1;
    }
    return 0;
}

static inline void tri_point4_isect(const lrt_point4 *blk, const tri_ray_ctx *rc,
                                    int point_type, float *best_t, float *best_u,
                                    uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float t, u;
        if (tri_point_isect_one(rc, *best_t, blk->cx[lane], blk->cy[lane],
                                blk->cz[lane], blk->r[lane], blk->nx[lane],
                                blk->ny[lane], blk->nz[lane], blk->ry[lane],
                                blk->angle[lane],
                                point_type, &t, &u)) {
            *best_t = t;
            *best_u = u;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Polynomial helpers shared by the ruled-ribbon kernels ---------------- *
 * Horner evaluation of c0 + c1 u + ... + c_deg u^deg and its derivative. */
static float tri_poly_eval(const float *c, int deg, float u) {
    float r = c[deg];
    for (int j = deg - 1; j >= 0; j--) r = r * u + c[j];
    return r;
}

static float tri_poly_deriv(const float *c, int deg, float u) {
    if (deg < 1) return 0.0f;
    float r = (float)deg * c[deg];
    for (int j = deg - 1; j >= 1; j--) r = r * u + (float)j * c[j];
    return r;
}

/* All real roots of the polynomial in [0,1], sorted ascending and
 * deduplicated at 1e-6. Returns the count (<= deg). deg is 1..4.
 *
 * Degree >= 3 splits [0,1] at the critical points (roots of the derivative,
 * found recursively), then refines each sign-change bracket with a
 * safeguarded Newton-bisection. */
static int tri_poly_roots_01(const float *c_in, int deg, float roots[4]) {
    float c[5];
    /* Scale to max |c| = 1: the tolerances below are then relative, so short
     * segments (coefficients of order length^2) keep their roots. */
    float cmax = 0.0f;
    for (int j = 0; j <= deg; j++) cmax = fmaxf(cmax, fabsf(c_in[j]));
    if (!(cmax > 0.0f)) return 0;
    for (int j = 0; j <= deg; j++) c[j] = c_in[j] / cmax;
    /* Trim: drop leading coefficients negligible against the rest. */
    while (deg > 0) {
        float s = 0.0f;
        for (int j = 0; j < deg; j++) s += fabsf(c[j]);
        if (fabsf(c[deg]) > 1e-7f * s) break;
        deg--;
    }
    if (deg == 0) return 0;

    if (deg == 1) {
        if (c[1] == 0.0f) return 0;
        float x = -c[0] / c[1];
        if (!(x >= 0.0f && x <= 1.0f)) return 0;
        roots[0] = x;
        return 1;
    }
    if (deg == 2) {
        float disc = c[1] * c[1] - 4.0f * c[2] * c[0];
        if (!(disc >= 0.0f)) return 0;
        float sq = sqrtf(disc);
        float q = -0.5f * (c[1] + copysignf(sq, c[1]));
        float r0, r1;
        if (q != 0.0f) {
            r0 = q / c[2];
            r1 = c[0] / q;
        } else {
            r0 = r1 = -c[1] / (2.0f * c[2]);
        }
        if (r0 > r1) {
            float tmp = r0;
            r0 = r1;
            r1 = tmp;
        }
        int n = 0;
        if (r0 >= 0.0f && r0 <= 1.0f) roots[n++] = r0;
        if (r1 >= 0.0f && r1 <= 1.0f && (n == 0 || r1 - roots[n - 1] > 1e-6f))
            roots[n++] = r1;
        return n;
    }

    /* deg >= 3: critical points from the derivative, then bracket refinement. */
    float dc[5] = {0, 0, 0, 0, 0};
    for (int j = 0; j < deg; j++) dc[j] = (float)(j + 1) * c[j + 1];
    float crit[4];
    int ncrit = tri_poly_roots_01(dc, deg - 1, crit);

    float scale = 1.0f;
    for (int j = 0; j <= deg; j++) scale = fmaxf(scale, fabsf(c[j]));

    int n = 0;
    float a = 0.0f;
    for (int i = 0; i <= ncrit; i++) {
        float b = (i == ncrit) ? 1.0f : crit[i];
        if (!(b > a)) continue;
        float fa = tri_poly_eval(c, deg, a);
        float fb = tri_poly_eval(c, deg, b);
        if (fa == 0.0f) {
            if (n < 4) roots[n++] = a;
        } else if (fa * fb <= 0.0f) {
            float lo = a, hi = b, x = 0.5f * (a + b);
            int ok = 0;
            for (int it = 0; it < 16; it++) {
                float f = tri_poly_eval(c, deg, x);
                float df = tri_poly_deriv(c, deg, x);
                if (fabsf(f) <= 1e-6f * scale) {
                    ok = 1;
                    break;
                }
                if ((f < 0.0f) == (fa < 0.0f)) lo = x;
                else hi = x;
                float xn = 0.0f;
                if (df != 0.0f) xn = x - f / df;
                if (!(xn > lo && xn < hi)) xn = 0.5f * (lo + hi);
                x = xn;
                if (hi - lo <= 1e-6f) {
                    x = 0.5f * (lo + hi);
                    ok = 1;
                    break;
                }
            }
            (void)ok;
            if (n < 4) roots[n++] = x;
        }
        if (i == ncrit && fb == 0.0f && n < 4) roots[n++] = b;
        a = b;
        if (n >= deg) break;
    }
    /* Sort + dedupe. */
    for (int i = 1; i < n; i++) {
        float key = roots[i];
        int j = i - 1;
        while (j >= 0 && roots[j] > key) {
            roots[j + 1] = roots[j];
            j--;
        }
        roots[j + 1] = key;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m > 0 && roots[i] - roots[m - 1] <= 1e-6f) continue;
        roots[m++] = roots[i];
    }
    return m;
}

/* ---- Flat (ribbon) linear curve: ray-facing quad ------------------------- *
 * A segment p0(r0)->p1(r1) drawn as a ribbon whose width direction faces the
 * ray: b = normalize(cross(p1-p0, dir)); quad corners p0+-r0*b, p1+-r1*b. This is
 * the world-space equivalent of embree's ray-space ribbon for linear curves. */
static int tri_flat_isect_one(const tri_ray_ctx *rc, float best_t,
                              const float p0[3], float r0, const float p1[3],
                              float r1, float *t_out, float *u_out) {
    float dx = rc->dir[0], dy = rc->dir[1], dz = rc->dir[2];
    float Tx = p1[0] - p0[0], Ty = p1[1] - p0[1], Tz = p1[2] - p0[2];
    float bx = Ty * dz - Tz * dy, by = Tz * dx - Tx * dz, bz = Tx * dy - Ty * dx;
    float bl2 = bx * bx + by * by + bz * bz;
    if (bl2 <= 1e-20f) return 0; /* ray ~parallel to the tangent: ribbon edge-on */
    float invb = 1.0f / sqrtf(bl2);
    bx *= invb; by *= invb; bz *= invb;
    float q[4][3];
    q[0][0] = p0[0] + r0 * bx; q[0][1] = p0[1] + r0 * by; q[0][2] = p0[2] + r0 * bz;
    q[1][0] = p1[0] + r1 * bx; q[1][1] = p1[1] + r1 * by; q[1][2] = p1[2] + r1 * bz;
    q[2][0] = p1[0] - r1 * bx; q[2][1] = p1[1] - r1 * by; q[2][2] = p1[2] - r1 * bz;
    q[3][0] = p0[0] - r0 * bx; q[3][1] = p0[1] - r0 * by; q[3][2] = p0[2] - r0 * bz;

    float Tl2 = Tx * Tx + Ty * Ty + Tz * Tz;
    float best = best_t, hit_s = 0.0f;
    int hit = 0;
    /* two triangles (q0,q1,q2) and (q0,q2,q3), double-sided Moller-Trumbore */
    for (int tri = 0; tri < 2; tri++) {
        const float *a = q[0];
        const float *bb = tri == 0 ? q[1] : q[2];
        const float *cc = tri == 0 ? q[2] : q[3];
        float e1x = bb[0] - a[0], e1y = bb[1] - a[1], e1z = bb[2] - a[2];
        float e2x = cc[0] - a[0], e2y = cc[1] - a[1], e2z = cc[2] - a[2];
        float px = dy * e2z - dz * e2y, py = dz * e2x - dx * e2z,
              pz = dx * e2y - dy * e2x;
        float det = e1x * px + e1y * py + e1z * pz;
        if (tri_isect_det_parallel(e1x, e1y, e1z, e2x, e2y, e2z, det)) continue;
        float inv = 1.0f / det;
        float tvx = rc->org[0] - a[0], tvy = rc->org[1] - a[1],
              tvz = rc->org[2] - a[2];
        float u = (tvx * px + tvy * py + tvz * pz) * inv;
        if (!(u >= 0.0f && u <= 1.0f)) continue;
        float qx = tvy * e1z - tvz * e1y, qy = tvz * e1x - tvx * e1z,
              qz = tvx * e1y - tvy * e1x;
        float v = (dx * qx + dy * qy + dz * qz) * inv;
        if (!(v >= 0.0f && u + v <= 1.0f)) continue;
        float t = (e2x * qx + e2y * qy + e2z * qz) * inv;
        if (!(t >= rc->tmin && t < best)) continue;
        best = t;
        hit = 1;
        float hpx = rc->org[0] + t * dx, hpy = rc->org[1] + t * dy,
              hpz = rc->org[2] + t * dz;
        float s = Tl2 > 0.0f ? ((hpx - p0[0]) * Tx + (hpy - p0[1]) * Ty +
                                (hpz - p0[2]) * Tz) / Tl2
                             : 0.0f;
        hit_s = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
    }
    if (hit) {
        *t_out = best;
        *u_out = hit_s;
    }
    return hit;
}

static inline void tri_flat4_isect(const lrt_flat4 *blk, const tri_ray_ctx *rc,
                                   float *best_t, float *best_u,
                                   uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p0[3] = {blk->p0x[lane], blk->p0y[lane], blk->p0z[lane]};
        float p1[3] = {blk->p1x[lane], blk->p1y[lane], blk->p1z[lane]};
        float t, u;
        if (tri_flat_isect_one(rc, *best_t, p0, blk->r0[lane], p1, blk->r1[lane],
                               &t, &u)) {
            *best_t = t;
            *best_u = u;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Ruled ribbons ------------------------------------------------------- *
 * S(u,v) = C(u) + v*w(u), u in [0,1], v in [-1,1], with C a Bezier
 * centreline and w the linearly interpolated half-width bitangent. A ray hits
 * the surface where the skew line through C(u) along w(u) meets it, i.e. where
 * (C(u) - O) is coplanar with d and w(u). Coplanarity is the polynomial
 * k(u) = ((C(u)-O) x d) . w(u); each root is recovered to (t, v) by solving the
 * 3x3 system [d | w | n] with n = d x w (Yuksel 2022 / Reshetov 2022). */
static inline float tri_rib_dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static inline void tri_rib_cross(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
/* Reference point on the ray near the curve midpoint: the origin O used for
 * the coplanarity polynomial (any point on the ray works, this one keeps the
 * coefficients small). */
static inline void tri_rib_ref_origin(const tri_ray_ctx *rc,
                                      const float pmid[3], float O[3],
                                      float *tref) {
    float dd = tri_rib_dot(rc->dir, rc->dir);
    float t = 0.0f;
    if (dd > 1e-20f) {
        float m[3] = {pmid[0] - rc->org[0], pmid[1] - rc->org[1],
                      pmid[2] - rc->org[2]};
        t = tri_rib_dot(m, rc->dir) / dd;
        if (!(t > 0.0f)) t = 0.0f;
    }
    for (int a = 0; a < 3; a++) O[a] = rc->org[a] + t * rc->dir[a];
    *tref = t;
}
/* Bernstein-form sign test for a cubic in power basis: reject when the
 * control values do not straddle zero. */
static inline int tri_rib_bern_reject3(float k0, float k1, float k2, float k3) {
    float b0 = k0;
    float b1 = k0 + k1 / 3.0f;
    float b2 = k0 + 2.0f * k1 / 3.0f + k2 / 3.0f;
    float b3 = k0 + k1 + k2 + k3;
    if (b0 > 0.0f && b1 > 0.0f && b2 > 0.0f && b3 > 0.0f) return 1;
    if (b0 < 0.0f && b1 < 0.0f && b2 < 0.0f && b3 < 0.0f) return 1;
    return 0;
}
static inline int tri_rib_bern_reject4(float k0, float k1, float k2, float k3,
                                       float k4) {
    float b0 = k0;
    float b1 = k0 + k1 / 4.0f;
    float b2 = k0 + k1 / 2.0f + k2 / 6.0f;
    float b3 = k0 + 3.0f * k1 / 4.0f + k2 / 2.0f + k3 / 4.0f;
    float b4 = k0 + k1 + k2 + k3 + k4;
    if (b0 > 0.0f && b1 > 0.0f && b2 > 0.0f && b3 > 0.0f && b4 > 0.0f) return 1;
    if (b0 < 0.0f && b1 < 0.0f && b2 < 0.0f && b3 < 0.0f && b4 < 0.0f) return 1;
    return 0;
}

/* Oriented quadratic ribbon. Reports u and v_hit = 0.5*(v_signed+1). */
static int tri_ribbon_isect_one(const tri_ray_ctx *rc, float best_t,
                                const float p0[3], const float p1[3],
                                const float p2[3], const float w0[3],
                                const float w1[3], float *t_out, float *u_out,
                                float *v_out) {
    float c0[3], c1[3], c2[3], dw[3];
    for (int a = 0; a < 3; a++) {
        c0[a] = p0[a];
        c1[a] = 2.0f * (p1[a] - p0[a]);
        c2[a] = p0[a] - 2.0f * p1[a] + p2[a];
        dw[a] = w1[a] - w0[a];
    }
    float pmid[3] = {0.25f * p0[0] + 0.5f * p1[0] + 0.25f * p2[0],
                     0.25f * p0[1] + 0.5f * p1[1] + 0.25f * p2[1],
                     0.25f * p0[2] + 0.5f * p1[2] + 0.25f * p2[2]};
    float O[3], tref;
    tri_rib_ref_origin(rc, pmid, O, &tref);
    float m0[3] = {c0[0] - O[0], c0[1] - O[1], c0[2] - O[2]};
    float q0[3], q1[3], q2[3];
    tri_rib_cross(m0, rc->dir, q0);
    tri_rib_cross(c1, rc->dir, q1);
    tri_rib_cross(c2, rc->dir, q2);
    float k0 = tri_rib_dot(q0, w0);
    float k1 = tri_rib_dot(q1, w0) + tri_rib_dot(q0, dw);
    float k2 = tri_rib_dot(q2, w0) + tri_rib_dot(q1, dw);
    float k3 = tri_rib_dot(q2, dw);
    if (tri_rib_bern_reject3(k0, k1, k2, k3)) return 0;
    float k[4] = {k0, k1, k2, k3};
    float roots[4];
    int nr = tri_poly_roots_01(k, 3, roots);
    int hit = 0;
    float bt = best_t, bu = 0.0f, bv = 0.0f;
    for (int i = 0; i < nr; i++) {
        float u = roots[i];
        float C[3], w[3];
        for (int a = 0; a < 3; a++) {
            C[a] = c0[a] + c1[a] * u + c2[a] * u * u;
            w[a] = w0[a] + u * dw[a];
        }
        float n[3];
        tri_rib_cross(rc->dir, w, n);
        float den = tri_rib_dot(n, n);
        if (den <= 1e-20f) continue;
        float Co[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
        float cw[3], cd[3];
        tri_rib_cross(Co, w, cw);
        tri_rib_cross(Co, rc->dir, cd);
        float s = tri_rib_dot(cw, n) / den;
        float vs = tri_rib_dot(cd, n) / den;
        float t = tref + s;
        if (!(vs >= -1.0f && vs <= 1.0f)) continue;
        if (!(t >= rc->tmin && t < bt)) continue;
        bt = t;
        bu = u;
        bv = 0.5f * (vs + 1.0f);
        hit = 1;
    }
    if (!hit) return 0;
    *t_out = bt;
    *u_out = bu;
    *v_out = bv;
    return 1;
}

static inline void tri_ribbon4_isect(const lrt_ribbon4 *blk,
                                     const tri_ray_ctx *rc, float *best_t,
                                     float *best_u, float *best_v,
                                     uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p0[3] = {blk->p0x[lane], blk->p0y[lane], blk->p0z[lane]};
        float p1[3] = {blk->p1x[lane], blk->p1y[lane], blk->p1z[lane]};
        float p2[3] = {blk->p2x[lane], blk->p2y[lane], blk->p2z[lane]};
        float w0[3] = {blk->w0x[lane], blk->w0y[lane], blk->w0z[lane]};
        float w1[3] = {blk->w1x[lane], blk->w1y[lane], blk->w1z[lane]};
        float t, u, v;
        if (tri_ribbon_isect_one(rc, *best_t, p0, p1, p2, w0, w1, &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* Ray-facing quadratic ribbon: the width direction is perpendicular to both
 * C'(u) and the ray, so the 2D projection of C onto the plane perpendicular to
 * d is a planar curve and the hit is where the ray's projection lies inside the
 * ribbon of half-width r(u) around it. */
static int tri_rfribbon_isect_one(const tri_ray_ctx *rc, float best_t,
                                  const float p0[3], const float p1[3],
                                  const float p2[3], float r0, float r1,
                                  float *t_out, float *u_out, float *v_out) {
    float dlen = sqrtf(tri_rib_dot(rc->dir, rc->dir));
    if (!(dlen > 1e-20f)) return 0;
    float dhat[3] = {rc->dir[0] / dlen, rc->dir[1] / dlen,
                     rc->dir[2] / dlen};
    float axis[3] = {0.0f, 0.0f, 0.0f};
    axis[fabsf(dhat[0]) < 0.9f ? 0 : 1] = 1.0f;
    float e1[3], e2[3];
    tri_rib_cross(dhat, axis, e1);
    float el = sqrtf(tri_rib_dot(e1, e1));
    if (!(el > 1e-20f)) return 0;
    for (int a = 0; a < 3; a++) e1[a] /= el;
    tri_rib_cross(dhat, e1, e2);

    float c0[3], c1[3], c2[3];
    for (int a = 0; a < 3; a++) {
        c0[a] = p0[a];
        c1[a] = 2.0f * (p1[a] - p0[a]);
        c2[a] = p0[a] - 2.0f * p1[a] + p2[a];
    }
    float pmid[3] = {0.25f * p0[0] + 0.5f * p1[0] + 0.25f * p2[0],
                     0.25f * p0[1] + 0.5f * p1[1] + 0.25f * p2[1],
                     0.25f * p0[2] + 0.5f * p1[2] + 0.25f * p2[2]};
    float O[3], tref;
    tri_rib_ref_origin(rc, pmid, O, &tref);

    float a0[2], a1[2], a2[2];
    {
        float m[3] = {c0[0] - O[0], c0[1] - O[1], c0[2] - O[2]};
        a0[0] = tri_rib_dot(m, e1);
        a0[1] = tri_rib_dot(m, e2);
        a1[0] = tri_rib_dot(c1, e1);
        a1[1] = tri_rib_dot(c1, e2);
        a2[0] = tri_rib_dot(c2, e1);
        a2[1] = tri_rib_dot(c2, e2);
    }
    /* Coefficients of (C2D . C2D'). */
    float g0 = a0[0] * a1[0] + a0[1] * a1[1];
    float g1 = 2.0f * (a0[0] * a2[0] + a0[1] * a2[1]) +
               a1[0] * a1[0] + a1[1] * a1[1];
    float g2 = 3.0f * (a1[0] * a2[0] + a1[1] * a2[1]);
    float g3 = 2.0f * (a2[0] * a2[0] + a2[1] * a2[1]);
    if (tri_rib_bern_reject3(g0, g1, g2, g3)) return 0;
    float g[4] = {g0, g1, g2, g3};
    float roots[4];
    int nr = tri_poly_roots_01(g, 3, roots);
    int hit = 0;
    float bt = best_t, bu = 0.0f, bv = 0.0f;
    for (int i = 0; i < nr; i++) {
        float u = roots[i];
        float x[2] = {a0[0] + a1[0] * u + a2[0] * u * u,
                     a0[1] + a1[1] * u + a2[1] * u * u};
        float xp[2] = {a1[0] + 2.0f * a2[0] * u, a1[1] + 2.0f * a2[1] * u};
        float xl2 = xp[0] * xp[0] + xp[1] * xp[1];
        if (xl2 <= 1e-20f) continue;
        float r = r0 + u * (r1 - r0);
        if (!(r > 0.0f)) continue;
        float invl = 1.0f / sqrtf(xl2);
        float b2[2] = {-xp[1] * invl, xp[0] * invl};
        /* w = r*b2, and the hit satisfies O + s*d = C + vs*w, whose projection
         * onto the plane perpendicular to d is O2D = C2D + vs*r*b2, i.e.
         * vs = -(x . b2)/r with x = C2D - O2D. */
        float vs = -(x[0] * b2[0] + x[1] * b2[1]) / r;
        if (!(fabsf(vs) <= 1.0f)) continue;
        float C[3];
        for (int a = 0; a < 3; a++)
            C[a] = c0[a] + c1[a] * u + c2[a] * u * u;
        float Co[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
        float s = tri_rib_dot(Co, dhat);
        float t = tref + s / dlen;
        if (!(t >= rc->tmin && t < bt)) continue;
        bt = t;
        bu = u;
        bv = 0.5f * (vs + 1.0f);
        hit = 1;
    }
    if (!hit) return 0;
    *t_out = bt;
    *u_out = bu;
    *v_out = bv;
    return 1;
}

static inline void tri_rfribbon4_isect(const lrt_rfribbon4 *blk,
                                       const tri_ray_ctx *rc, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p0[3] = {blk->p0x[lane], blk->p0y[lane], blk->p0z[lane]};
        float p1[3] = {blk->p1x[lane], blk->p1y[lane], blk->p1z[lane]};
        float p2[3] = {blk->p2x[lane], blk->p2y[lane], blk->p2z[lane]};
        float t, u, v;
        if (tri_rfribbon_isect_one(rc, *best_t, p0, p1, p2, blk->r0[lane],
                                   blk->r1[lane], &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* Oriented cubic ribbon: same construction as the quadratic kernel with a
 * cubic centreline, so the coplanarity polynomial has degree 4. */
static int tri_ribbon3_isect_one(const tri_ray_ctx *rc, float best_t,
                                 const float p0[3], const float p1[3],
                                 const float p2[3], const float p3[3],
                                 const float w0[3], const float w1[3],
                                 float *t_out, float *u_out, float *v_out) {
    float c0[3], c1[3], c2[3], c3[3], dw[3];
    for (int a = 0; a < 3; a++) {
        c0[a] = p0[a];
        c1[a] = 3.0f * (p1[a] - p0[a]);
        c2[a] = 3.0f * (p0[a] - 2.0f * p1[a] + p2[a]);
        c3[a] = -p0[a] + 3.0f * p1[a] - 3.0f * p2[a] + p3[a];
        dw[a] = w1[a] - w0[a];
    }
    float pmid[3] = {0.125f * p0[0] + 0.375f * p1[0] + 0.375f * p2[0] +
                         0.125f * p3[0],
                     0.125f * p0[1] + 0.375f * p1[1] + 0.375f * p2[1] +
                         0.125f * p3[1],
                     0.125f * p0[2] + 0.375f * p1[2] + 0.375f * p2[2] +
                         0.125f * p3[2]};
    float O[3], tref;
    tri_rib_ref_origin(rc, pmid, O, &tref);
    float q[5][3];
    {
        float m0[3] = {c0[0] - O[0], c0[1] - O[1], c0[2] - O[2]};
        tri_rib_cross(m0, rc->dir, q[0]);
        tri_rib_cross(c1, rc->dir, q[1]);
        tri_rib_cross(c2, rc->dir, q[2]);
        tri_rib_cross(c3, rc->dir, q[3]);
    }
    float k[5];
    for (int i = 0; i <= 4; i++) {
        float acc = 0.0f;
        if (i <= 3) acc += tri_rib_dot(q[i], w0);
        if (i >= 1) acc += tri_rib_dot(q[i - 1], dw);
        k[i] = acc;
    }
    if (tri_rib_bern_reject4(k[0], k[1], k[2], k[3], k[4])) return 0;
    float roots[4];
    int nr = tri_poly_roots_01(k, 4, roots);
    int hit = 0;
    float bt = best_t, bu = 0.0f, bv = 0.0f;
    for (int i = 0; i < nr; i++) {
        float u = roots[i];
        float C[3], w[3];
        for (int a = 0; a < 3; a++) {
            C[a] = c0[a] + u * (c1[a] + u * (c2[a] + u * c3[a]));
            w[a] = w0[a] + u * dw[a];
        }
        float n[3];
        tri_rib_cross(rc->dir, w, n);
        float den = tri_rib_dot(n, n);
        if (den <= 1e-20f) continue;
        float Co[3] = {C[0] - O[0], C[1] - O[1], C[2] - O[2]};
        float cw[3], cd[3];
        tri_rib_cross(Co, w, cw);
        tri_rib_cross(Co, rc->dir, cd);
        float s = tri_rib_dot(cw, n) / den;
        float vs = tri_rib_dot(cd, n) / den;
        float t = tref + s;
        if (!(vs >= -1.0f && vs <= 1.0f)) continue;
        if (!(t >= rc->tmin && t < bt)) continue;
        bt = t;
        bu = u;
        bv = 0.5f * (vs + 1.0f);
        hit = 1;
    }
    if (!hit) return 0;
    *t_out = bt;
    *u_out = bu;
    *v_out = bv;
    return 1;
}

static inline void tri_ribbon3_4_isect(const lrt_ribbon3_4 *blk,
                                      const tri_ray_ctx *rc, float *best_t,
                                      float *best_u, float *best_v,
                                      uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p0[3] = {blk->p0x[lane], blk->p0y[lane], blk->p0z[lane]};
        float p1[3] = {blk->p1x[lane], blk->p1y[lane], blk->p1z[lane]};
        float p2[3] = {blk->p2x[lane], blk->p2y[lane], blk->p2z[lane]};
        float p3[3] = {blk->p3x[lane], blk->p3y[lane], blk->p3z[lane]};
        float w0[3] = {blk->w0x[lane], blk->w0y[lane], blk->w0z[lane]};
        float w1[3] = {blk->w1x[lane], blk->w1y[lane], blk->w1z[lane]};
        float t, u, v;
        if (tri_ribbon3_isect_one(rc, *best_t, p0, p1, p2, p3, w0, w1, &t, &u,
                                  &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Round cubic Bezier curve (Embree sweep) ----------------------------- *
 * Subdivide [0,1], seed a Newton (Jacobian) iteration from a bounding capsule
 * per sub-interval, and converge to the exact tube surface. Port of embree's
 * curve_intersector_sweep.h (intersect_bezier_iterative_jacobian). cp holds 4
 * control points, each xyz + radius (16 floats). */
/* Build-time pre-subdivision: split each input cubic into this many tight
 * sub-arcs so the BVH culls well and the runtime sweep stays cheap. */
#define TRI_BEZ_BUILD_SPLIT 2

/* Cubic Bezier: position+radius P[4], 1st deriv dP[4], 2nd deriv ddP[4]. */
static inline void tri_bez_eval(const float cp[16], float u, float P[4],
                                float dP[4], float ddP[4]) {
    float u1 = 1.0f - u;
    for (int c = 0; c < 4; c++) {
        float B0 = cp[c], B1 = cp[4 + c], B2 = cp[8 + c], B3 = cp[12 + c];
        P[c] = u1 * u1 * u1 * B0 + 3.0f * u1 * u1 * u * B1 +
               3.0f * u1 * u * u * B2 + u * u * u * B3;
        float e0 = B1 - B0, e1 = B2 - B1, e2 = B3 - B2;
        dP[c] = 3.0f * (u1 * u1 * e0 + 2.0f * u1 * u * e1 + u * u * e2);
        ddP[c] = 6.0f * (u1 * (B2 - 2.0f * B1 + B0) + u * (B3 - 2.0f * B2 + B1));
    }
}

/* de Casteljau split of a cubic (4 control points, xyz+radius) at parameter t
 * into the two halves L (restriction to [0,t]) and R ([t,1]). */
static void tri_bez_split(const float c[16], float t, float L[16], float R[16]) {
    for (int k = 0; k < 4; k++) {
        float P0 = c[k], P1 = c[4 + k], P2 = c[8 + k], P3 = c[12 + k];
        float ab = P0 + (P1 - P0) * t, bc = P1 + (P2 - P1) * t,
              cd = P2 + (P3 - P2) * t;
        float abc = ab + (bc - ab) * t, bcd = bc + (cd - bc) * t;
        float abcd = abc + (bcd - abc) * t;
        L[k] = P0; L[4 + k] = ab; L[8 + k] = abc; L[12 + k] = abcd;
        R[k] = abcd; R[4 + k] = bcd; R[8 + k] = cd; R[12 + k] = P3;
    }
}

/* Control points of the sub-cubic restricted to [a,b] (0 <= a < b <= 1). */
static void tri_bez_subcurve(const float cp[16], float a, float b,
                             float out[16]) {
    float L[16], R[16];
    tri_bez_split(cp, b, L, R); /* L = restriction to [0,b] */
    if (a > 0.0f) {
        float L2[16];
        tri_bez_split(L, a / b, L2, out); /* out = right part = [a,b] */
    } else {
        memcpy(out, L, 16 * sizeof(float));
    }
}

/* 2D Newton on (u,t): f = dot(R,T) (perpendicular foot), g = dist-to-axis -
 * radius (tube surface). cp is in ray-local space (ray origin at 0), dir = ray
 * direction. Returns 1 and fills t,u on a converged in-range hit. */
static int tri_cone_seed(const float dir[3], float tmin, float best,
                         const float p0[3], float r0, const float p1[3],
                         float r1, float *t_out, float *s_out);

/* Round Bezier curve = union of balls B(C(u), r(u)) (the canal surface; the
 * same model as round-linear curves). A surface point x = t*dir (ray origin at
 * the local 0) with contact parameter u satisfies the envelope conditions
 *   F = R.C'(u) + r(u) r'(u) = 0,   G = |R| - r(u) = 0,   R = x - C(u).
 * (The former model, foot R.T = 0 with |R_perp| = r, is a normal-plane circle
 * sweep; it differs from the union of balls by O(r r') and left ~1e-3 relative
 * residuals, measured by formal/tools/primhitcheck.c.) Newton on (u, t);
 * converged when |G| and |F|/|C'| are below eps at the point that is returned.
 * Reports whether the contact faces the ray (front: R.dir < 0). */
static int tri_bez_newton(const float cp[16], const float dir[3], float tmin,
                          float u, float t, float best_t, float *t_out,
                          float *u_out, int *front, float ulo, float uhi) {
    for (int it = 0; it < 12; it++) {
        float P[4], dP[4], ddP[4];
        tri_bez_eval(cp, u, P, dP, ddP);
        float Rx = t * dir[0] - P[0], Ry = t * dir[1] - P[1],
              Rz = t * dir[2] - P[2];
        float r = P[3] > 0.0f ? P[3] : 0.0f, dr = P[3] > 0.0f ? dP[3] : 0.0f;
        float lenR = sqrtf(Rx * Rx + Ry * Ry + Rz * Rz);
        float dpd = dP[0] * dP[0] + dP[1] * dP[1] + dP[2] * dP[2];
        if (!(lenR > 1e-30f) || !(dpd > 1e-30f)) return 0;
        float RdP = Rx * dP[0] + Ry * dP[1] + Rz * dP[2];
        float F = RdP + r * dr;
        float G = lenR - r;
        float plen = sqrtf(P[0] * P[0] + P[1] * P[1] + P[2] * P[2]);
        float eps = 2e-7f * (1.0f + plen) + 1e-6f * r;
        float dFdu = -dpd + (Rx * ddP[0] + Ry * ddP[1] + Rz * ddP[2]) + dr * dr +
                     (P[3] > 0.0f ? r * ddP[3] : 0.0f);
        /* F = 0 is only stationarity of |R|^2 - r^2 in u; a contact needs a
         * MINIMUM (dF/du < 0), else x is at distance r(u) from C(u) but inside
         * the tube around another u (concave side of a bend) */
        if (fabsf(G) < eps && fabsf(F) < eps * sqrtf(dpd) && !(dFdu < 0.0f)) return 0;
        if (fabsf(G) < eps && fabsf(F) < eps * sqrtf(dpd)) {
            *front = (Rx * dir[0] + Ry * dir[1] + Rz * dir[2]) <= 0.0f;
            *t_out = t;
            *u_out = u;
            if (t >= tmin && t < best_t && u >= 0.0f && u <= 1.0f) return 1;
            return 2; /* converged, outside [tmin, best) or u outside [0,1] */
        }
        float dFdt = dir[0] * dP[0] + dir[1] * dP[1] + dir[2] * dP[2];
        float dGdu = -RdP / lenR - dr;
        float dGdt = (Rx * dir[0] + Ry * dir[1] + Rz * dir[2]) / lenR;
        float det = dFdu * dGdt - dFdt * dGdu;
        if (!(fabsf(det) > 1e-30f)) return 0;
        float invd = 1.0f / det;
        float du = (dGdt * F - dFdt * G) * invd, dt = (dFdu * G - dGdu * F) * invd;
        /* float noise floor: the step itself is below eps and the residual is
         * within 16 eps -> this point is as converged as fp32 allows */
        if (fabsf(du) * sqrtf(dpd) + fabsf(dt) * sqrtf(dir[0] * dir[0] + dir[1] * dir[1] +
                                                       dir[2] * dir[2]) < eps &&
            fabsf(G) < 16.0f * eps && fabsf(F) < 16.0f * eps * sqrtf(dpd) && dFdu < 0.0f) {
            *front = (Rx * dir[0] + Ry * dir[1] + Rz * dir[2]) <= 0.0f;
            *t_out = t;
            *u_out = u;
            if (t >= tmin && t < best_t && u >= 0.0f && u <= 1.0f) return 1;
            return 2; /* converged, outside [tmin, best) or u outside [0,1] */
        }
        if (!(fabsf(du) < 1.0f)) du = du > 0.0f ? 0.25f : -0.25f; /* damp wild steps */
        u -= du;
        t -= dt;
        (void)ulo; (void)uhi;
        if (u < -0.05f) u = -0.05f;
        if (u > 1.05f) u = 1.05f;
    }
    return 0;
}

/* Distance from x to the union of balls over u in [a,b] (the leaf sub-arc's
 * tube): min_u |x - C(u)| - r(u), by sampling + golden-section refinement.
 * Returns the distance and the minimizing u. */
static float tri_bez_leaf_dist(const float cp[16], float a, float b,
                               const float x[3], float *u_best) {
    enum { NS = 6 };
    float bu = a, bd = 3.4e38f;
    for (int i = 0; i <= NS; i++) {
        float u = a + (b - a) * (float)i / (float)NS;
        float P[4], dP[4], ddP[4];
        tri_bez_eval(cp, u, P, dP, ddP);
        float dx = x[0] - P[0], dy = x[1] - P[1], dz = x[2] - P[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz) - (P[3] > 0.0f ? P[3] : 0.0f);
        if (d < bd) { bd = d; bu = u; }
    }
    float step = (b - a) / (float)NS;
    float lo = bu - step < a ? a : bu - step, hi = bu + step > b ? b : bu + step;
    /* safeguarded Newton on phi'(u), phi = |x - C(u)| - r(u), bracketed by the
     * samples around the best one (bisection when a step leaves the bracket);
     * ~5 evaluations instead of 28 golden-section ones */
    float u = bu;
    for (int it = 0; it < 6; it++) {
        float P[4], dP[4], ddP[4];
        tri_bez_eval(cp, u, P, dP, ddP);
        float wx = x[0] - P[0], wy = x[1] - P[1], wz = x[2] - P[2];
        float wl = sqrtf(wx * wx + wy * wy + wz * wz);
        if (!(wl > 1e-30f)) break;
        float r = P[3] > 0.0f ? P[3] : 0.0f;
        float dr = P[3] > 0.0f ? dP[3] : 0.0f, ddr = P[3] > 0.0f ? ddP[3] : 0.0f;
        float d = wl - r;
        if (d < bd) { bd = d; bu = u; }
        float wd = wx * dP[0] + wy * dP[1] + wz * dP[2];
        float g1 = -wd / wl - dr;
        float g2 = (dP[0] * dP[0] + dP[1] * dP[1] + dP[2] * dP[2] -
                    (wx * ddP[0] + wy * ddP[1] + wz * ddP[2])) / wl -
                   wd * wd / (wl * wl * wl) - ddr;
        if (g1 > 0.0f) hi = u; else lo = u;
        float un = (g2 > 0.0f) ? u - g1 / g2 : 0.5f * (lo + hi);
        if (!(un > lo && un < hi)) un = 0.5f * (lo + hi);
        if (fabsf(un - u) < 1e-6f * (b - a)) { u = un; break; }
        u = un;
    }
    {
        float P[4], dP[4], ddP[4];
        tri_bez_eval(cp, u, P, dP, ddP);
        float wx = x[0] - P[0], wy = x[1] - P[1], wz = x[2] - P[2];
        float d = sqrtf(wx * wx + wy * wy + wz * wz) - (P[3] > 0.0f ? P[3] : 0.0f);
        if (d < bd) { bd = d; bu = u; }
    }
    *u_best = bu;
    return bd;
}

/* Warm-started leaf distance: 3 Gauss-Newton foot-point steps on |x - C(u)|^2
 * from the previous u (clamped to [a,b]). A leaf sub-arc is short and nearly
 * straight, so the foot moves little between sphere-tracing steps; the full
 * sampled search (tri_bez_leaf_dist) seeds the first step. */
static float tri_bez_leaf_dist_warm(const float cp[16], float a, float b,
                                    const float x[3], float *u_io) {
    float u = *u_io, P[4], dP[4], ddP[4];
    for (int it = 0; it < 3; it++) {
        tri_bez_eval(cp, u, P, dP, ddP);
        float wx = x[0] - P[0], wy = x[1] - P[1], wz = x[2] - P[2];
        float g = wx * dP[0] + wy * dP[1] + wz * dP[2];
        float h = dP[0] * dP[0] + dP[1] * dP[1] + dP[2] * dP[2] -
                  (wx * ddP[0] + wy * ddP[1] + wz * ddP[2]);
        if (!(h > 1e-30f)) h = dP[0] * dP[0] + dP[1] * dP[1] + dP[2] * dP[2] + 1e-30f;
        u += g / h;
        u = u < a ? a : (u > b ? b : u);
    }
    float best = 3.4e38f, bu = u;
    /* the foot minimizes |x - C|, not |x - C| - r: also try the interval ends,
     * where the end balls give the minimum (a warm foot that slid to an
     * interior local minimum overestimated the distance there) */
    float cand[3] = {u, a, b};
    for (int k = 0; k < 3; k++) {
        tri_bez_eval(cp, cand[k], P, dP, ddP);
        float dx = x[0] - P[0], dy = x[1] - P[1], dz = x[2] - P[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz) - (P[3] > 0.0f ? P[3] : 0.0f);
        if (d < best) { best = d; bu = cand[k]; }
    }
    *u_io = bu;
    return best;
}

/* Nearest hit of the ray (origin 0) on the leaf sub-arc [a,b] of a round cubic
 * Bezier, within [tmin, best). Fast path: Newton from the bounding-cone seed,
 * accepted only if converged and front-facing. Otherwise sphere-trace the leaf
 * tube's exact distance from the entry of a sphere that encloses it (so the
 * first contact is found, never the exit), then polish with Newton. The cone
 * seed itself is never reported as a hit (it lies on the inflated bounding
 * cone, not the curve). */
/* Slow path of tri_bez_leaf_solve: sphere-trace the exact leaf-tube distance
 * (u restricted to [a,b], so end balls are included) from the entry of a
 * capsule that encloses the tube, so the FIRST contact in [tmin, best) is
 * found; polished by Newton. */
static int tri_bez_leaf_trace(const float cp[16], const float dir[3], float tmin,
                              float best, float a, float b, const float P0p[3],
                              float r0c, const float P3p[3], float r3c,
                              float *t_out, float *u_out) {
    float th, uh;
    int front;
    float slack = (b - a) * (1.0f / 64.0f);
    /* enclosing sphere of the leaf tube (chord midpoint, half chord
     * + capsule radius), entry point */
    float cx = 0.5f * (P0p[0] + P3p[0]), cy = 0.5f * (P0p[1] + P3p[1]),
          cz = 0.5f * (P0p[2] + P3p[2]);
    float hx = 0.5f * (P3p[0] - P0p[0]), hy = 0.5f * (P3p[1] - P0p[1]),
          hz = 0.5f * (P3p[2] - P0p[2]);
    float Rs = sqrtf(hx * hx + hy * hy + hz * hz) + (r0c > r3c ? r0c : r3c);
    float dd = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
    float dn = sqrtf(dd);
    float tc = (cx * dir[0] + cy * dir[1] + cz * dir[2]) / dd;
    float qx = tc * dir[0] - cx, qy = tc * dir[1] - cy, qz = tc * dir[2] - cz;
    float q2 = qx * qx + qy * qy + qz * qz;
    if (q2 > Rs * Rs) return 0;
    float half = sqrtf((Rs * Rs - q2) / dd);
    float t = tc - half, t1 = tc + half;
    {
        /* tighter start: entry into the capsule of radius rcap around the chord
         * segment (it contains the leaf tube: every point of the sub-arc is
         * within maxperp of the segment, and r <= the max CP radius). Entry =
         * min over the two end spheres and the cylinder part over the segment;
         * no entry at all -> the ray misses the tube. */
        float rcap = r0c > r3c ? r0c : r3c, rc2 = rcap * rcap;
        float tent = 3.4e38f;
        const float *E[2] = {P0p, P3p};
        for (int e = 0; e < 2; e++) {
            float pc = (E[e][0] * dir[0] + E[e][1] * dir[1] + E[e][2] * dir[2]) / dd;
            float wx = pc * dir[0] - E[e][0], wy = pc * dir[1] - E[e][1], wz = pc * dir[2] - E[e][2];
            float w2 = wx * wx + wy * wy + wz * wz;
            if (w2 <= rc2) {
                float te = pc - sqrtf((rc2 - w2) / dd);
                if (te < tent) tent = te;
            }
        }
        float ax = P3p[0] - P0p[0], ay = P3p[1] - P0p[1], az = P3p[2] - P0p[2];
        float aa = ax * ax + ay * ay + az * az;
        if (aa > 1e-30f) {
            /* |(t d - P0) x A|^2 = rcap^2 |A|^2 : quadratic in t */
            float dxa[3] = {dir[1] * az - dir[2] * ay, dir[2] * ax - dir[0] * az, dir[0] * ay - dir[1] * ax};
            float pxa[3] = {P0p[1] * az - P0p[2] * ay, P0p[2] * ax - P0p[0] * az, P0p[0] * ay - P0p[1] * ax};
            float qa = dxa[0] * dxa[0] + dxa[1] * dxa[1] + dxa[2] * dxa[2];
            float qb = -2.0f * (dxa[0] * pxa[0] + dxa[1] * pxa[1] + dxa[2] * pxa[2]);
            float qc = pxa[0] * pxa[0] + pxa[1] * pxa[1] + pxa[2] * pxa[2] - rc2 * aa;
            float disc = qb * qb - 4.0f * qa * qc;
            if (qa > 1e-30f && disc >= 0.0f) {
                float te = (-qb - sqrtf(disc)) / (2.0f * qa);
                float sx = te * dir[0] - P0p[0], sy = te * dir[1] - P0p[1], sz = te * dir[2] - P0p[2];
                float sp = (sx * ax + sy * ay + sz * az) / aa;
                if (sp >= 0.0f && sp <= 1.0f && te < tent) tent = te;
            }
        }
        if (tent == 3.4e38f) return 0;
        /* fp guard: back off a little (the trace only needs to start outside) */
        tent -= (rcap + 1e-6f * (1.0f + sqrtf(cx * cx + cy * cy + cz * cz))) / dn * 1e-3f;
        if (tent > t) t = tent;
    }
    if (t < tmin) t = tmin;
    if (t1 > best) t1 = best;
    float plen = sqrtf(cx * cx + cy * cy + cz * cz);
    float u = 0.5f * (a + b), tprev = t, tsafe = t; /* tsafe: verified outside */
    float eps = 2e-7f * (1.0f + plen) + 1e-6f * (r0c > r3c ? r0c : r3c);
    for (int it = 0; it < 160 && t < t1; it++) {
        float x[3] = {t * dir[0], t * dir[1], t * dir[2]};
        /* full search on the first step and every 8th (guards against a wrong
         * local foot); warm Gauss-Newton foot otherwise */
        float d = (it & 7) == 0 ? tri_bez_leaf_dist(cp, a, b, x, &u)
                                : tri_bez_leaf_dist_warm(cp, a, b, x, &u);
        if (d < eps && (it & 7) != 0) {
            /* about to accept on a warm (possibly overestimating) distance:
             * confirm with the full search, which also catches having marched
             * inside the tube unnoticed */
            d = tri_bez_leaf_dist(cp, a, b, x, &u);
        }
        if (d < -eps && it > 0) {
            /* overshot into the tube (the warm foot can overestimate the
             * distance): bisect back to the sign change with the full search,
             * from the last point a FULL search verified to be outside */
            float lo = tsafe, hi = t;
            (void)tprev;
            for (int k = 0; k < 32; k++) {
                float mid = 0.5f * (lo + hi), xm[3] = {mid * dir[0], mid * dir[1], mid * dir[2]};
                float um, dm = tri_bez_leaf_dist(cp, a, b, xm, &um);
                if (dm < 0.0f) { hi = mid; u = um; } else lo = mid;
            }
            t = hi;
            float xh[3] = {t * dir[0], t * dir[1], t * dir[2]};
            d = tri_bez_leaf_dist(cp, a, b, xh, &u);
        }
        if (d < eps) {
            if (tri_bez_newton(cp, dir, tmin, u, t, best, &th, &uh, &front, a - slack,
                               b + slack) == 1 &&
                fabsf(th - t) * dn < 4.0f * (eps + fabsf(d))) {
                *t_out = th;
                *u_out = uh;
            } else {
                *t_out = t;
                *u_out = u;
            }
            return *t_out >= tmin && *t_out < best;
        }
        tprev = t;
        if ((it & 7) == 0 && d > 0.0f) tsafe = t + 0.9f * d / dn; /* full-search step: safe */
        t += 0.9f * d / dn;
    }
    return 0;
    return 0;
}

static int tri_bez_leaf_solve(const float cp[16], const float dir[3], float tmin,
                              float best, float a, float b, const float P0p[3],
                              float r0c, const float P3p[3], float r3c,
                              float *t_out, float *u_out, int anyhit) {
    float tseg, s;
    if (!tri_cone_seed(dir, tmin, best, P0p, r0c, P3p, r3c, &tseg, &s)) return 0;
    float th, uh;
    int front;
    float slack = (b - a) * (1.0f / 64.0f);
    int nr = tri_bez_newton(cp, dir, tmin, a + s * (b - a), tseg, best, &th, &uh, &front,
                            a - slack, b + slack);
    /* The fast path speaks for THIS leaf only if Newton's contact stays inside
     * [a,b] (slack 1/64 of the leaf): a contact elsewhere on the curve is a
     * valid surface point but not this leaf's nearest, and contacts on the
     * leaf's end balls (u pinned at a or b, where F != 0) are only found by the
     * u-restricted sphere trace below. */
    int inleaf = uh >= a - slack && uh <= b + slack;
    /* any-hit (shadow rays): any converged, residual-verified surface point in
     * [tmin, best) with u in [0,1] proves occlusion; nearest-ness is moot */
    if (anyhit && nr == 1) {
        *t_out = th;
        *u_out = uh;
        return 1;
    }
    if (nr == 1 && front && inleaf) {
        *t_out = th;
        *u_out = uh;
        return 1;
    }
    /* converged to this leaf's ENTRY contact (front-facing) but beyond the
     * current best: a short leaf tube is entered once, so nothing nearer here
     * (checked: primhitcheck "C farther" stays 0) */
    if (nr == 2 && front && inleaf && th >= best && uh >= 0.0f && uh <= 1.0f) return 0;
    /* a valid front contact elsewhere on the curve: keep it as a candidate and
     * only search this leaf for something nearer (the final answer is the
     * minimum over every leaf's own nearest, so this stays exact) */
    int cand = (nr == 1 && front);
    float ct = th, cu = uh;
    if (cand) best = ct;
    if (tri_bez_leaf_trace(cp, dir, tmin, best, a, b, P0p, r0c, P3p, r3c, t_out, u_out))
        return 1;
    if (cand) {
        *t_out = ct;
        *u_out = cu;
        return 1;
    }
    return 0;
}

/* Lean tapered-cone seed (cone tangent to spheres p0(r0)->p1(r1), no neighbor
 * CSG and no begin/end conditionals): nearest ray hit in [tmin,best) over the
 * cone (y in [0,g]) and the two end-sphere caps (y<0 at p0, y>g at p1). Ray
 * origin is the local 0; returns t and the axial parameter s in [0,1]. A seed
 * for the Bezier Newton, so it is only approximate. */
static int tri_cone_seed(const float dir[3], float tmin, float best,
                         const float p0[3], float r0, const float p1[3],
                         float r1, float *t_out, float *s_out) {
    float dOdO = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
    if (dOdO <= 0.0f) return 0;
    float rcp_dOdO = 1.0f / dOdO;
    /* re-center the (local) origin near the segment for stability */
    float cx = 0.5f * (p0[0] + p1[0]), cy = 0.5f * (p0[1] + p1[1]),
          cz = 0.5f * (p0[2] + p1[2]);
    float dt = (cx * dir[0] + cy * dir[1] + cz * dir[2]) * rcp_dOdO;
    float ox = dt * dir[0], oy = dt * dir[1], oz = dt * dir[2];
    float dPx = p1[0] - p0[0], dPy = p1[1] - p0[1], dPz = p1[2] - p0[2];
    float dPdP = dPx * dPx + dPy * dPy + dPz * dPz;
    float dr = r1 - r0, r0dr = r0 * dr, g = dPdP - dr * dr;
    float Ox = ox - p0[0], Oy = oy - p0[1], Oz = oz - p0[2];
    float OdP = Ox * dPx + Oy * dPy + Oz * dPz;
    float dOdP = dir[0] * dPx + dir[1] * dPy + dir[2] * dPz;
    float yp = OdP + r0dr;

    float lo = best, slo = 0.0f;
    int hit = 0;
    if (g > 0.0f) {
        float OO = Ox * Ox + Oy * Oy + Oz * Oz;
        float OdO = dir[0] * Ox + dir[1] * Oy + dir[2] * Oz;
        float A = g * dOdO - dOdP * dOdP;
        float B = 2.0f * (g * OdO - dOdP * yp);
        float C = g * OO - OdP * OdP - r0 * r0 * dPdP - 2.0f * r0dr * OdP;
        float D = B * B - 4.0f * A * C;
        if (D >= 0.0f && (A > 1e-18f || A < -1e-18f)) {
            float Q = sqrtf(D), rcp2A = 1.0f / (2.0f * A);
            for (int k = 0; k < 2; k++) {
                float tl = (k == 0 ? (-B - Q) : (-B + Q)) * rcp2A;
                float y = yp + tl * dOdP;
                if (y > -1.2e-7f && y <= g) {
                    float tw = dt + tl;
                    if (tw >= tmin && tw < lo) {
                        lo = tw;
                        float s = y / g;
                        slo = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
                        hit = 1;
                    }
                }
            }
        }
    }
    for (int e = 0; e < 2; e++) { /* end-sphere caps: p0 (y<0), p1 (y>g) */
        const float *c = e ? p1 : p0;
        float rc = e ? r1 : r0;
        float Ex = ox - c[0], Ey = oy - c[1], Ez = oz - c[2];
        float EdO = Ex * dir[0] + Ey * dir[1] + Ez * dir[2];
        float h2 = EdO * EdO - dOdO * (Ex * Ex + Ey * Ey + Ez * Ez - rc * rc);
        if (h2 < 0.0f) continue;
        float tl = (-EdO - sqrtf(h2)) * rcp_dOdO;
        float y = yp + tl * dOdP;
        if (e ? (y > g) : (y < 0.0f)) {
            float tw = dt + tl;
            if (tw >= tmin && tw < lo) {
                lo = tw;
                slo = e ? 1.0f : 0.0f;
                hit = 1;
            }
        }
    }
    if (hit) {
        *t_out = lo;
        *s_out = slo;
    }
    return hit;
}

static int tri_bez_isect_one(const float cp_in[16], const tri_ray_ctx *rc,
                             float best_t, float *t_out, float *u_out, int anyhit) {
    /* translate control points to ray-local space (ray origin at 0) */
    float cp[16];
    for (int k = 0; k < 4; k++) {
        cp[k * 4 + 0] = cp_in[k * 4 + 0] - rc->org[0];
        cp[k * 4 + 1] = cp_in[k * 4 + 1] - rc->org[1];
        cp[k * 4 + 2] = cp_in[k * 4 + 2] - rc->org[2];
        cp[k * 4 + 3] = cp_in[k * 4 + 3];
    }
    tri_ray_ctx rcl = *rc;
    rcl.org[0] = rcl.org[1] = rcl.org[2] = 0.0f;
    const float dir[3] = {rc->dir[0], rc->dir[1], rc->dir[2]};
    const float tmin = rc->tmin;

    float best = best_t, bu = 0.0f;
    int hit = 0;

    /* Adaptive subdivision: recurse [a,b] only where the ray comes within the
     * sub-arc's bounding capsule (chord Pa..Pb + control-polygon bulge + max
     * radius), so far regions of the curve cost only a cheap reject. At max
     * depth, seed a tapered cone over the leaf interval and refine with Newton.
     * Binary recursion -> up to 2^BEZ_MAXDEPTH leaf intervals. */
    enum { BEZ_MAXDEPTH = 5 };
    struct {
        float a, b;
        int depth;
    } stk[2 * BEZ_MAXDEPTH + 2];
    int sp = 0;
    stk[sp].a = 0.0f;
    stk[sp].b = 1.0f;
    stk[sp].depth = 0;
    sp++;
    while (sp > 0) {
        float a = stk[--sp].a, b = stk[sp].b;
        int depth = stk[sp].depth;
        float h = b - a;
        float Pa[4], dPa[4], dda[4], Pb[4], dPb[4], ddb[4];
        tri_bez_eval(cp, a, Pa, dPa, dda);
        tri_bez_eval(cp, b, Pb, dPb, ddb);
        /* sub-arc bound (de Casteljau inner CPs P1=Pa+dPa*h/3, P2=Pb-dPb*h/3) */
        float cxd = Pb[0] - Pa[0], cyd = Pb[1] - Pa[1], czd = Pb[2] - Pa[2];
        float cl2 = cxd * cxd + cyd * cyd + czd * czd;
        float maxperp = 0.0f;
        if (cl2 > 1e-20f) {
            float inv = 1.0f / cl2;
            float mid[2][3] = {
                {Pa[0] + dPa[0] * h / 3.0f, Pa[1] + dPa[1] * h / 3.0f,
                 Pa[2] + dPa[2] * h / 3.0f},
                {Pb[0] - dPb[0] * h / 3.0f, Pb[1] - dPb[1] * h / 3.0f,
                 Pb[2] - dPb[2] * h / 3.0f}};
            for (int m = 0; m < 2; m++) {
                float wx = mid[m][0] - Pa[0], wy = mid[m][1] - Pa[1],
                      wz = mid[m][2] - Pa[2];
                float tt = (wx * cxd + wy * cyd + wz * czd) * inv;
                /* distance to the chord SEGMENT (clamped), not its line: the cull
                 * below measures the ray against the segment, and distance to a
                 * segment is convex, so its max over the control hull is at a
                 * control point (a line distance missed overshooting sub-arcs) */
                tt = tt < 0.0f ? 0.0f : (tt > 1.0f ? 1.0f : tt);
                float dx = wx - tt * cxd, dy = wy - tt * cyd, dz = wz - tt * czd;
                float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > maxperp) maxperp = d2;
            }
            maxperp = sqrtf(maxperp);
        }
        float r1w = Pa[3] + dPa[3] * h / 3.0f, r2w = Pb[3] - dPb[3] * h / 3.0f;
        float r0c = Pa[3] > r1w ? Pa[3] : r1w;
        float r3c = Pb[3] > r2w ? Pb[3] : r2w;
        r0c = (r0c > 0.0f ? r0c : 0.0f) + maxperp;
        r3c = (r3c > 0.0f ? r3c : 0.0f) + maxperp;

        /* cheap conservative reject: ray vs the bounding capsule (chord, rcap),
         * via the closest ray-to-segment distance (robust for any orientation). */
        float rcap = r0c > r3c ? r0c : r3c;
        {
            float a_ = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
            float bb = dir[0] * cxd + dir[1] * cyd + dir[2] * czd;
            float cc = cl2;
            float w0x = -Pa[0], w0y = -Pa[1], w0z = -Pa[2]; /* org=0 */
            float dd = dir[0] * w0x + dir[1] * w0y + dir[2] * w0z;
            float ed = cxd * w0x + cyd * w0y + czd * w0z;
            float den = a_ * cc - bb * bb;
            float ss = den > 1e-20f ? (a_ * ed - bb * dd) / den : 0.0f;
            ss = ss < 0.0f ? 0.0f : (ss > 1.0f ? 1.0f : ss);
            float tr = (bb * ss - dd) / (a_ > 1e-20f ? a_ : 1e-20f);
            tr = tr < tmin ? tmin : (tr > best ? best : tr);
            ss = (bb * tr + ed) / (cc > 1e-20f ? cc : 1e-20f);
            ss = ss < 0.0f ? 0.0f : (ss > 1.0f ? 1.0f : ss);
            float gx = tr * dir[0] - (Pa[0] + ss * cxd);
            float gy = tr * dir[1] - (Pa[1] + ss * cyd);
            float gz = tr * dir[2] - (Pa[2] + ss * czd);
            if (gx * gx + gy * gy + gz * gz > rcap * rcap) continue;
        }

        if (depth >= BEZ_MAXDEPTH) {
            /* leaf: tapered-cone seed + Newton over [a,b] */
            if (r0c > 0.0f || r3c > 0.0f) {
                float P0p[3] = {Pa[0], Pa[1], Pa[2]},
                      P3p[3] = {Pb[0], Pb[1], Pb[2]};
                float th, uh;
                if (tri_bez_leaf_solve(cp, dir, tmin, best, a, b, P0p, r0c, P3p,
                                       r3c, &th, &uh, anyhit)) {
                    best = th;
                    bu = uh;
                    hit = 1;
                    if (anyhit) break;
                }
            }
        } else {
            float m = 0.5f * (a + b);
            stk[sp].a = a;
            stk[sp].b = m;
            stk[sp].depth = depth + 1;
            sp++;
            stk[sp].a = m;
            stk[sp].b = b;
            stk[sp].depth = depth + 1;
            sp++;
        }
    }
    if (hit) {
        *t_out = best;
        *u_out = bu;
    }
    return hit;
}

static inline void tri_bez4_isect(const lrt_bez4 *blk, const tri_ray_ctx *rc,
                                  float *best_t, float *best_u,
                                  uint32_t *best_prim, int anyhit) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float cp[16] = {
            blk->b0x[lane], blk->b0y[lane], blk->b0z[lane], blk->b0r[lane],
            blk->b1x[lane], blk->b1y[lane], blk->b1z[lane], blk->b1r[lane],
            blk->b2x[lane], blk->b2y[lane], blk->b2z[lane], blk->b2r[lane],
            blk->b3x[lane], blk->b3y[lane], blk->b3z[lane], blk->b3r[lane]};
        float t, u;
        if (tri_bez_isect_one(cp, rc, *best_t, &t, &u, anyhit)) {
            *best_t = t;
            *best_u = u;
            *best_prim = blk->prim[lane];
            if (anyhit) return;
        }
    }
}

#define TRI_INV_2PI 0.15915494309189535f
#define TRI_INV_PI 0.31830988618379067f

/* Ray vs one sphere lane of a generic-width sphere block (f = 4 float arrays
 * cx,cy,cz,r of `bw` lanes). dir is NOT normalized, so t is in units of |dir|
 * like the rest of the library. Returns 1 on a hit in [tmin, t_best); writes t
 * and (u,v) = spherical coords (longitude, latitude) of the surface normal. */
static inline int tri_sph_isect_lane(const float *f, int bw, int lane,
                                     const tri_ray_ctx *rc, float t_best,
                                     float *t, float *u, float *v) {
    float cx = f[0 * bw + lane], cy = f[1 * bw + lane], cz = f[2 * bw + lane];
    float r = f[3 * bw + lane];
    if (r <= 0.0f) return 0;
    float ocx = rc->org[0] - cx, ocy = rc->org[1] - cy, ocz = rc->org[2] - cz;
    float a = rc->dir[0] * rc->dir[0] + rc->dir[1] * rc->dir[1] +
              rc->dir[2] * rc->dir[2];
    if (a <= 1e-20f) return 0;
    float b = ocx * rc->dir[0] + ocy * rc->dir[1] + ocz * rc->dir[2];
    float c = ocx * ocx + ocy * ocy + ocz * ocz - r * r;
    float disc = b * b - a * c;
    if (disc < 0.0f) return 0;
    float sq = sqrtf(disc);
    float inv_a = 1.0f / a;
    float tt = (-b - sq) * inv_a;
    if (!(tt >= rc->tmin && tt < t_best)) {
        tt = (-b + sq) * inv_a; /* near root behind tmin: try the far root */
        if (!(tt >= rc->tmin && tt < t_best)) return 0;
    }
    float nx = (ocx + tt * rc->dir[0]) / r;
    float ny = (ocy + tt * rc->dir[1]) / r;
    float nz = (ocz + tt * rc->dir[2]) / r;
    float cl = ny < -1.0f ? -1.0f : (ny > 1.0f ? 1.0f : ny);
    *t = tt;
    *u = atan2f(nz, nx) * TRI_INV_2PI + 0.5f;
    *v = acosf(cl) * TRI_INV_PI;
    return 1;
}

/* c2lean-verified quadratic core of tri_sph_isect_lane: the near ray/sphere
 * root (-b - sqrt(disc))/a, with the same fp32 evaluation order as the full
 * intersector. The guards and far-root fallback stay in the caller. */
static inline float tri_sph_quad_core(const float org[3], const float dir[3],
                                      float cx, float cy, float cz, float r) {
    float ocx = org[0] - cx, ocy = org[1] - cy, ocz = org[2] - cz;
    float a = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
    float b = ocx * dir[0] + ocy * dir[1] + ocz * dir[2];
    float c = ocx * ocx + ocy * ocy + ocz * ocz - r * r;
    float disc = b * b - a * c;
    float sq = sqrtf(disc);
    float inv_a = 1.0f / a;
    return (-b - sq) * inv_a;
}

/* Ray vs one sphere lane, any-hit only: returns 1 if hit in [tmin, tmax]. */
static inline int tri_sph_occluded_lane(const float *f, int bw, int lane,
                                        const tri_ray_ctx *rc, float tmax) {
    float cx = f[0 * bw + lane], cy = f[1 * bw + lane], cz = f[2 * bw + lane];
    float r = f[3 * bw + lane];
    if (r <= 0.0f) return 0;
    float ocx = rc->org[0] - cx, ocy = rc->org[1] - cy, ocz = rc->org[2] - cz;
    float a = rc->dir[0] * rc->dir[0] + rc->dir[1] * rc->dir[1] +
              rc->dir[2] * rc->dir[2];
    if (a <= 1e-20f) return 0;
    float b = ocx * rc->dir[0] + ocy * rc->dir[1] + ocz * rc->dir[2];
    float c = ocx * ocx + ocy * ocy + ocz * ocz - r * r;
    float disc = b * b - a * c;
    if (disc < 0.0f) return 0;
    float sq = sqrtf(disc);
    float inv_a = 1.0f / a;
    float t0 = (-b - sq) * inv_a;
    if (t0 >= rc->tmin && t0 <= tmax) return 1;
    float t1 = (-b + sq) * inv_a;
    return t1 >= rc->tmin && t1 <= tmax;
}

/* Decode a quantized node's child bounds to floats (scalar fallback path). */
static inline void tri_bvh8q_decode(const lrt_bvh8q_node *n, float *lo_x,
                                    float *lo_y, float *lo_z, float *hi_x,
                                    float *hi_y, float *hi_z) {
    for (int i = 0; i < 8; i++) {
        lo_x[i] = n->org[0] + (float)n->qlo_x[i] * n->scale[0];
        lo_y[i] = n->org[1] + (float)n->qlo_y[i] * n->scale[1];
        lo_z[i] = n->org[2] + (float)n->qlo_z[i] * n->scale[2];
        hi_x[i] = n->org[0] + (float)n->qhi_x[i] * n->scale[0];
        hi_y[i] = n->org[1] + (float)n->qhi_y[i] * n->scale[1];
        hi_z[i] = n->org[2] + (float)n->qhi_z[i] * n->scale[2];
    }
}

/* Scalar slab test for slot `i` of SoA bounds arrays. */
static inline int tri_slab_scalar(const float *lo_x, const float *lo_y,
                                  const float *lo_z, const float *hi_x,
                                  const float *hi_y, const float *hi_z, int i,
                                  const tri_ray_ctx *rc, float t_best,
                                  float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    /* Plane NaN (0*inf: parallel ray on the plane) must land where the
     * following max/min drop it: min(th, tl) returns NaN for a NaN tl (dropped
     * as a first max operand / via tmin), and tl for a NaN th; max(tl, th) is
     * symmetric. sinv is +inf (never -inf) for d == 0, so only these two
     * cases occur. Mirrored by the SSE/AVX2 node tests below. */
    float tlx = (lo_x[i] - rc->org[0]) * rc->sinv[0];
    float thx = (hi_x[i] - rc->org[0]) * rc->sinv[0];
    float tly = (lo_y[i] - rc->org[1]) * rc->sinv[1];
    float thy = (hi_y[i] - rc->org[1]) * rc->sinv[1];
    float tlz = (lo_z[i] - rc->org[2]) * rc->sinv[2];
    float thz = (hi_z[i] - rc->org[2]) * rc->sinv[2];
    float tnx = tri_minf(thx, tlx), tfx = tri_maxf(tlx, thx);
    float tny = tri_minf(thy, tly), tfy = tri_maxf(tly, thy);
    float tnz = tri_minf(thz, tlz), tfz = tri_maxf(tlz, thz);
#else
    float tlx = (lo_x[i] - rc->org[0]) * rc->invd[0];
    float thx = (hi_x[i] - rc->org[0]) * rc->invd[0];
    float tly = (lo_y[i] - rc->org[1]) * rc->invd[1];
    float thy = (hi_y[i] - rc->org[1]) * rc->invd[1];
    float tlz = (lo_z[i] - rc->org[2]) * rc->invd[2];
    float thz = (hi_z[i] - rc->org[2]) * rc->invd[2];
    float tnx = tri_minf(tlx, thx), tfx = tri_maxf(tlx, thx);
    float tny = tri_minf(tly, thy), tfy = tri_maxf(tly, thy);
    float tnz = tri_minf(tlz, thz), tfz = tri_maxf(tlz, thz);
#endif
    float tnear = tri_maxf(tri_maxf(tnx, tny), tri_maxf(tnz, rc->tmin));
    float tfar = tri_minf(tri_minf(tfx, tfy), tri_minf(tfz, t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    /* Ize-style conservative far bound: tfar *= (1 + 10u) (binary32 0x3f800005).
     * formal/LightRT/Robust/Slab.lean proves that a factor K with
     * 1 + g3 <= (1 - g3)(1 - u) K (e.g. 1 + 2 g4 <= 1 + 10u) rules out false
     * misses of this scalar test; without it, false misses exist
     * (Robust/SlabMissReal.lean, C/Proofs/SlabMiss.lean). On by default with
     * SLAB_ROBUST; mirrored in every CPU node slab (SSE/AVX2/quantized/SVE/
     * packets/TLAS) and the HIP/CUDA/Vulkan kernels (PLAN.md M21). */
    tfar = tfar * TRI_SLAB_K;
#endif
    *tnear_out = tnear;
    return tnear <= tfar;
}

/* c2lean core for one NODE step of `tri_intersect_scalar` (Tier 1: BVH
 * traversal refinement). Takes an already-decoded node's lo/hi arrays and
 * children, tests each child with the verified `tri_slab_scalar`, and emits
 * the hits in ascending tnear order into caller-provided buffers. Kept
 * config-independent: the cull bound is passed in (`tbest`), and the push key
 * is the raw slab tnear (the default, non-EXACT_NEAREST `TRI_PUSH_TN`; the EXN
 * key is composed separately via `tri_exn_key` / `ExnKeyRefines.lean`).
 * The caller writes the resulting hits onto the stack far-to-near. */
static inline int tri_traverse_node_core(const tri_ray_ctx *rc,
                                         const float *lo_x, const float *lo_y,
                                         const float *lo_z, const float *hi_x,
                                         const float *hi_y, const float *hi_z,
                                         const uint32_t *child, int nchildren,
                                         float tbest,
                                         uint32_t *out_ref, float *out_tnear) {
    int nhit = 0;
    for (int i = 0; i < nchildren; i++) {
        int ok;
        ok = tri_slab_scalar(lo_x, lo_y, lo_z, hi_x, hi_y, hi_z, i, rc, tbest,
                             &out_tnear[nhit]);
        if (ok) {
            float tn = out_tnear[nhit];
            int j = nhit;
            nhit = nhit + 1;
            while (j > 0 && out_tnear[j - 1] > tn) {
                out_tnear[j] = out_tnear[j - 1];
                out_ref[j] = out_ref[j - 1];
                j--;
            }
            out_tnear[j] = tn;
            out_ref[j] = child[i];
        }
    }
    return nhit;
}

/* c2lean core for the ascending-insertion half of a node step. Given the
 * per-child slab results (ok/tnear) and child refs, emits the passing children
 * in ascending tnear order into caller buffers. Factored separately so its
 * refinement is independent of the slab kernel (composed in Phase 2). */
static inline int tri_traverse_insert_core(const int *ok, const float *tn,
                                           const uint32_t *child, int n,
                                           uint32_t *out_ref, float *out_tnear) {
    int nhit = 0;
    for (int i = 0; i < n; i++) {
        if (ok[i]) {
            float t = tn[i];
            int j = nhit;
            nhit = nhit + 1;
            while (j > 0 && out_tnear[j - 1] > t) {
                out_tnear[j] = out_tnear[j - 1];
                out_ref[j] = out_ref[j - 1];
                j--;
            }
            out_tnear[j] = t;
            out_ref[j] = child[i];
        }
    }
    return nhit;
}

/* Scalar Moller-Trumbore on an explicit triangle (v0,v1,v2). Returns 1 and
 * writes t,u,v if the ray hits within [tmin, tbest). Shared by the quad/tetra
 * leaf intersectors. */
static inline int tri_mt_one(const float *o, const float *d, const float *v0,
                             const float *v1, const float *v2, float tmin,
                             float tbest, float *t, float *u, float *v) {
    float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
    float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
    float px = d[1] * e2[2] - d[2] * e2[1];
    float py = d[2] * e2[0] - d[0] * e2[2];
    float pz = d[0] * e2[1] - d[1] * e2[0];
    float det = e1[0] * px + e1[1] * py + e1[2] * pz;
    if (!(det <= -1e-12f || det >= 1e-12f)) return 0;
    float inv = 1.0f / det;
    float tvx = o[0] - v0[0], tvy = o[1] - v0[1], tvz = o[2] - v0[2];
    float uu = (tvx * px + tvy * py + tvz * pz) * inv;
    if (!(uu >= 0.0f && uu <= 1.0f)) return 0;
    float qx = tvy * e1[2] - tvz * e1[1];
    float qy = tvz * e1[0] - tvx * e1[2];
    float qz = tvx * e1[1] - tvy * e1[0];
    float vv = (d[0] * qx + d[1] * qy + d[2] * qz) * inv;
    if (!(vv >= 0.0f && uu + vv <= 1.0f)) return 0;
    float tt = (e2[0] * qx + e2[1] * qy + e2[2] * qz) * inv;
    if (!(tt >= tmin && tt < tbest)) return 0;
    *t = tt;
    *u = uu;
    *v = vv;
    return 1;
}

/* Watertight ray/triangle test (Woop, Benthin, Wald, JCGT 2013), same contract
 * as tri_mt_one. The ray is sheared so that it becomes +z through the origin;
 * a vertex's 2D image depends only on the vertex and the ray, and the 2D edge
 * functions are exactly antisymmetric in floating point, so a ray crossing an
 * edge shared by two triangles is never lost (proved in formal/: Robust/Woop
 * `woop_no_gap`, C/Proofs/WoopRefines). The paper's double-precision re-test of
 * exact-zero edge functions is omitted: ties may report a hit on both sides,
 * never on neither. Used by the quad/tetra leaves when LRT_TRI_WATERTIGHT. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static inline int tri_woop_one(const float *o, const float *d, const float *v0,
                               const float *v1, const float *v2, float tmin,
                               float tbest, float *t, float *u, float *v) {
    float a0 = copysignf(d[0], 1.0f);
    float a1 = copysignf(d[1], 1.0f);
    float a2 = copysignf(d[2], 1.0f);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    int kx = kz + 1;
    if (kx == 3) kx = 0;
    int ky = kx + 1;
    if (ky == 3) ky = 0;
    if (d[kz] < 0.0f) {
        int tmp = kx;
        kx = ky;
        ky = tmp;
    }
    float sx = d[kx] / d[kz];
    float sy = d[ky] / d[kz];
    float sz = 1.0f / d[kz];
    float ax = v0[kx] - o[kx], ay = v0[ky] - o[ky], az = v0[kz] - o[kz];
    float bx = v1[kx] - o[kx], by = v1[ky] - o[ky], bz = v1[kz] - o[kz];
    float cx = v2[kx] - o[kx], cy = v2[ky] - o[ky], cz = v2[kz] - o[kz];
    ax = ax - sx * az; ay = ay - sy * az;
    bx = bx - sx * bz; by = by - sy * bz;
    cx = cx - sx * cz; cy = cy - sy * cz;
    float ue = cx * by - cy * bx;
    float ve = ax * cy - ay * cx;
    float we = bx * ay - by * ax;
    if ((ue < 0.0f || ve < 0.0f || we < 0.0f) &&
        (ue > 0.0f || ve > 0.0f || we > 0.0f)) return 0;
    float det = ue + ve + we;
    if (det == 0.0f) return 0;
    float tt = (ue * (sz * az) + ve * (sz * bz) + we * (sz * cz)) / det;
    if (!(tt >= tmin && tt < tbest)) return 0;
    *t = tt;
    *u = ve / det;
    *v = we / det;
    return 1;
}

/* Scalar triangle-leaf lane test used by the scalar traversals. Under
 * LRT_TRI_WATERTIGHT_TRI it runs the watertight tri_woop_one on the scene's
 * exact vertices (formal: tri_woop_one_refines + woop_no_gap_bits); otherwise
 * Moller-Trumbore on the stored v0/e1/e2. */
static inline int tri_isect_lane_s(const lrt_tri_scene *s, const float *f, int bw,
                                   int lane, const tri_ray_ctx *rc, float t_best,
                                   float *t, float *u, float *v) {
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->wblk) {
        size_t b = (size_t)((const char *)f - (const char *)s->blocks) / tri_block_size(bw);
        const float *o = &s->wblk[b * 10 * (size_t)bw];
        float v0[3] = {o[0 * bw + lane], o[1 * bw + lane], o[2 * bw + lane]};
        float v1[3] = {o[3 * bw + lane], o[4 * bw + lane], o[5 * bw + lane]};
        float v2[3] = {o[6 * bw + lane], o[7 * bw + lane], o[8 * bw + lane]};
        return tri_woop_one(rc->org, rc->dir, v0, v1, v2, rc->tmin, t_best, t, u, v);
    }
#else
    (void)s;
#endif
    return tri_isect_lane(f, bw, lane, rc, t_best, t, u, v);
}

#ifdef LRT_TRI_WATERTIGHT
#define TRI_TRI_ONE tri_woop_one
#else
#define TRI_TRI_ONE tri_mt_one
#endif

/* Planar quad leaf: two triangles (v0,v1,v2) and (v0,v2,v3) per lane. */
static inline void tri_quad4_isect(const lrt_quad4 *blk, const tri_ray_ctx *rc,
                                   float *best_t, float *best_u, float *best_v,
                                   uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float v0[3] = {blk->x0[lane], blk->y0[lane], blk->z0[lane]};
        float v1[3] = {blk->x1[lane], blk->y1[lane], blk->z1[lane]};
        float v2[3] = {blk->x2[lane], blk->y2[lane], blk->z2[lane]};
        float v3[3] = {blk->x3[lane], blk->y3[lane], blk->z3[lane]};
        float t, u, v;
        if (TRI_TRI_ONE(rc->org, rc->dir, v0, v1, v2, rc->tmin, *best_t, &t, &u,
                       &v)) {
            *best_t = t; *best_u = u; *best_v = v; *best_prim = blk->prim[lane];
        }
        if (TRI_TRI_ONE(rc->org, rc->dir, v0, v2, v3, rc->tmin, *best_t, &t, &u,
                       &v)) {
            *best_t = t; *best_u = u; *best_v = v; *best_prim = blk->prim[lane];
        }
    }
}

/* Solid tetra leaf: nearest of the 4 triangular faces per lane. */
static inline void tri_tetra4_isect(const lrt_quad4 *blk, const tri_ray_ctx *rc,
                                    float *best_t, float *best_u, float *best_v,
                                    uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float p[4][3] = {
            {blk->x0[lane], blk->y0[lane], blk->z0[lane]},
            {blk->x1[lane], blk->y1[lane], blk->z1[lane]},
            {blk->x2[lane], blk->y2[lane], blk->z2[lane]},
            {blk->x3[lane], blk->y3[lane], blk->z3[lane]}};
        /* four faces (winding irrelevant for closest-hit) */
        static const int F[4][3] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
        for (int f = 0; f < 4; f++) {
            float t, u, v;
            if (TRI_TRI_ONE(rc->org, rc->dir, p[F[f][0]], p[F[f][1]], p[F[f][2]],
                           rc->tmin, *best_t, &t, &u, &v)) {
                *best_t = t; *best_u = u; *best_v = v;
                *best_prim = blk->prim[lane];
            }
        }
    }
}

/* Exact ray vs bilinear patch P(u,v) = bilerp(q00,q10,q11,q01). Corners are
 * stored in lrt_quad4 lanes as v0=q00, v1=q10, v2=q11, v3=q01 (around the face).
 * The ray (org+t*dir) meets the ruled line A(u)+v*D(u) where A(u)=q00+u*e10 and
 * D(u)=e00+u*(e11-e00); coplanarity dot(A(u)-org, dir x D(u))=0 is a quadratic
 * in u. For each root in [0,1] solve t,v from the two skew lines. */
/* c2lean-verified core of tri_bilin_one: the coefficients a, b, c of the
 * coplanarity quadratic a + b*u + c*u^2, with all cross/dot products expanded.
 * Straight-line fp32, so the c2lean bridge translates it and Ref.bilinQuadCore
 * refines it bit-for-bit. */
static inline void tri_bilin_quad_core(const float *o, const float *d,
                                       const float *q00, const float *q10,
                                       const float *q11, const float *q01,
                                       float *a_out, float *b_out,
                                       float *c_out) {
    float e10x = q10[0] - q00[0], e10y = q10[1] - q00[1], e10z = q10[2] - q00[2];
    float e00x = q01[0] - q00[0], e00y = q01[1] - q00[1], e00z = q01[2] - q00[2];
    float e11x = q11[0] - q10[0], e11y = q11[1] - q10[1], e11z = q11[2] - q10[2];
    float ddx = e11x - e00x, ddy = e11y - e00y, ddz = e11z - e00z;
    float q0x = q00[0] - o[0], q0y = q00[1] - o[1], q0z = q00[2] - o[2];
    float ax = d[1] * e00z - d[2] * e00y;
    float ay = d[2] * e00x - d[0] * e00z;
    float az = d[0] * e00y - d[1] * e00x;
    float bx = d[1] * ddz - d[2] * ddy;
    float by = d[2] * ddx - d[0] * ddz;
    float bz = d[0] * ddy - d[1] * ddx;
    float a = q0x * ax + q0y * ay + q0z * az;
    float c = e10x * bx + e10y * by + e10z * bz;
    float b = (q0x * bx + q0y * by + q0z * bz) + (e10x * ax + e10y * ay + e10z * az);
    *a_out = a;
    *b_out = b;
    *c_out = c;
}

static inline int tri_bilin_one(const float *o, const float *d,
                                const float *q00, const float *q10,
                                const float *q11, const float *q01, float tmin,
                                float best, float *t_out, float *u_out,
                                float *v_out) {
    float e10[3] = {q10[0] - q00[0], q10[1] - q00[1], q10[2] - q00[2]};
    float e00[3] = {q01[0] - q00[0], q01[1] - q00[1], q01[2] - q00[2]};
    float e11[3] = {q11[0] - q10[0], q11[1] - q10[1], q11[2] - q10[2]};
    float dd[3] = {e11[0] - e00[0], e11[1] - e00[1], e11[2] - e00[2]};
    float Q0[3] = {q00[0] - o[0], q00[1] - o[1], q00[2] - o[2]};
#define CROSS(r, a, b)                              \
    do {                                            \
        (r)[0] = (a)[1] * (b)[2] - (a)[2] * (b)[1]; \
        (r)[1] = (a)[2] * (b)[0] - (a)[0] * (b)[2]; \
        (r)[2] = (a)[0] * (b)[1] - (a)[1] * (b)[0]; \
    } while (0)
#define DOT(a, b) ((a)[0] * (b)[0] + (a)[1] * (b)[1] + (a)[2] * (b)[2])
    float a, b, c;
    tri_bilin_quad_core(o, d, q00, q10, q11, q01, &a, &b, &c);
    /* roots of a + b u + c u^2 = 0 */
    float roots[2];
    int nr = 0;
    if (c > -1e-20f && c < 1e-20f) {
        if (b > 1e-20f || b < -1e-20f) roots[nr++] = -a / b;
    } else {
        float disc = b * b - 4.0f * a * c;
        if (disc < 0.0f) return 0;
        float sq = sqrtf(disc);
        float q = -0.5f * (b + (b >= 0.0f ? sq : -sq));
        roots[nr++] = q / c;
        if (q > 1e-30f || q < -1e-30f) roots[nr++] = a / q;
    }
    int hit = 0;
    for (int i = 0; i < nr; i++) {
        float u = roots[i];
        if (!(u >= 0.0f && u <= 1.0f)) continue;
        float pa[3] = {Q0[0] + u * e10[0], Q0[1] + u * e10[1],
                       Q0[2] + u * e10[2]};
        float D[3] = {e00[0] + u * dd[0], e00[1] + u * dd[1], e00[2] + u * dd[2]};
        float n[3];
        CROSS(n, d, D);
        float den = DOT(n, n);
        if (den < 1e-30f) continue; /* ray parallel to the ruling */
        float paxD[3], paxd[3];
        CROSS(paxD, pa, D);
        CROSS(paxd, pa, d);
        float t = DOT(paxD, n) / den;
        float v = DOT(paxd, n) / den;
        if (!(v >= 0.0f && v <= 1.0f)) continue;
        if (!(t >= tmin && t < best)) continue;
        best = t;
        *t_out = t;
        *u_out = u;
        *v_out = v;
        hit = 1;
    }
#undef CROSS
#undef DOT
    return hit;
}

static inline void tri_bilin4_isect(const lrt_quad4 *blk, const tri_ray_ctx *rc,
                                    float *best_t, float *best_u, float *best_v,
                                    uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float q00[3] = {blk->x0[lane], blk->y0[lane], blk->z0[lane]};
        float q10[3] = {blk->x1[lane], blk->y1[lane], blk->z1[lane]};
        float q11[3] = {blk->x2[lane], blk->y2[lane], blk->z2[lane]};
        float q01[3] = {blk->x3[lane], blk->y3[lane], blk->z3[lane]};
        float t, u, v;
        if (tri_bilin_one(rc->org, rc->dir, q00, q10, q11, q01, rc->tmin,
                          *best_t, &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Bicubic Bézier surface patch (direct: adaptive subdiv + Newton) ------
 * cp[48] = 16 control points xyz, point k = j*4 + i (i=u idx, j=v idx),
 * component cp[k*3 + axis]. */
static inline void tri_bez_cubic1(float p0, float p1, float p2, float p3,
                                  float u, float *val, float *der) {
    float u1 = 1.0f - u;
    *val = u1 * u1 * u1 * p0 + 3.0f * u1 * u1 * u * p1 +
           3.0f * u1 * u * u * p2 + u * u * u * p3;
    *der = 3.0f * (u1 * u1 * (p1 - p0) + 2.0f * u1 * u * (p2 - p1) +
                   u * u * (p3 - p2));
}

/* S(u,v) + first partials. */
static inline void tri_bezpatch_eval(const float cp[48], float u, float v,
                                     float S[3], float dSdu[3], float dSdv[3]) {
    for (int axis = 0; axis < 3; axis++) {
        float R[4], dR[4];
        for (int j = 0; j < 4; j++) {
            tri_bez_cubic1(cp[(j * 4 + 0) * 3 + axis], cp[(j * 4 + 1) * 3 + axis],
                           cp[(j * 4 + 2) * 3 + axis], cp[(j * 4 + 3) * 3 + axis],
                           u, &R[j], &dR[j]);
        }
        float sv, dsv, su, tmp;
        tri_bez_cubic1(R[0], R[1], R[2], R[3], v, &sv, &dsv);
        tri_bez_cubic1(dR[0], dR[1], dR[2], dR[3], v, &su, &tmp);
        S[axis] = sv;
        dSdv[axis] = dsv;
        dSdu[axis] = su;
    }
}

#if LRT_TRI_PATCH_EVAL_SVE
/* SVE bicubic-patch evaluation: instead of 18 scalar 1D cubic evals, weight all
 * 16 control points at once on A64FX's 16-lane fp32 vector. The Bernstein basis
 * for (u,v) gives a 16-lane weight w[k] = Bu[k%4]*Bv[k>>2] (k = v*4+u, matching
 * the cp point order j*4+i); the surface point / partials are then per-axis
 * horizontal sums svaddv(w * cp_axis). Control points must be supplied as SoA
 * (one contiguous array per axis), transposed once per patch by the caller. */
static inline void tri_bern3(float u, float B[4], float dB[4]) {
    float u1 = 1.0f - u;
    B[0] = u1 * u1 * u1; B[1] = 3.0f * u1 * u1 * u;
    B[2] = 3.0f * u1 * u * u; B[3] = u * u * u;
    dB[0] = -3.0f * u1 * u1; dB[1] = 3.0f * u1 * u1 - 6.0f * u1 * u;
    dB[2] = 6.0f * u1 * u - 3.0f * u * u; dB[3] = 3.0f * u * u;
}
/* Build the three 16-lane weight vectors w (value), wu (d/du), wv (d/dv). */
static inline void tri_bicubic_weights_sve(float u, float v, svfloat32_t *w,
                                           svfloat32_t *wu, svfloat32_t *wv) {
    float Bu[4], dBu[4], Bv[4], dBv[4];
    tri_bern3(u, Bu, dBu);
    tri_bern3(v, Bv, dBv);
    svbool_t pg = svptrue_b32();
    svfloat32_t Bur = svld1rq_f32(pg, Bu);   /* lane k: Bu[k%4] (quad replicate) */
    svfloat32_t dBur = svld1rq_f32(pg, dBu);
    svfloat32_t Bvq = svld1rq_f32(pg, Bv);
    svfloat32_t dBvq = svld1rq_f32(pg, dBv);
    svuint32_t idx = svlsr_n_u32_x(pg, svindex_u32(0, 1), 2); /* k>>2 */
    svfloat32_t Bve = svtbl_f32(Bvq, idx);   /* lane k: Bv[k>>2] */
    svfloat32_t dBve = svtbl_f32(dBvq, idx);
    *w = svmul_f32_x(pg, Bur, Bve);
    *wu = svmul_f32_x(pg, dBur, Bve);
    *wv = svmul_f32_x(pg, Bur, dBve);
}
static inline void tri_bezpatch_eval_sve(const float *cpx, const float *cpy,
                                         const float *cpz, float u, float v,
                                         float S[3], float dSdu[3],
                                         float dSdv[3]) {
    svbool_t pg = svptrue_b32();
    svfloat32_t w, wu, wv;
    tri_bicubic_weights_sve(u, v, &w, &wu, &wv);
    svfloat32_t X = svld1_f32(pg, cpx), Y = svld1_f32(pg, cpy),
                Z = svld1_f32(pg, cpz);
    S[0] = svaddv_f32(pg, svmul_f32_x(pg, w, X));
    S[1] = svaddv_f32(pg, svmul_f32_x(pg, w, Y));
    S[2] = svaddv_f32(pg, svmul_f32_x(pg, w, Z));
    dSdu[0] = svaddv_f32(pg, svmul_f32_x(pg, wu, X));
    dSdu[1] = svaddv_f32(pg, svmul_f32_x(pg, wu, Y));
    dSdu[2] = svaddv_f32(pg, svmul_f32_x(pg, wu, Z));
    dSdv[0] = svaddv_f32(pg, svmul_f32_x(pg, wv, X));
    dSdv[1] = svaddv_f32(pg, svmul_f32_x(pg, wv, Y));
    dSdv[2] = svaddv_f32(pg, svmul_f32_x(pg, wv, Z));
}
#define TRI_BEZ_EVAL(cp, cx, cy, cz, u, v, S, du, dv) \
    tri_bezpatch_eval_sve(cx, cy, cz, u, v, S, du, dv)
#else
#define TRI_BEZ_EVAL(cp, cx, cy, cz, u, v, S, du, dv) \
    tri_bezpatch_eval(cp, u, v, S, du, dv)
#endif

/* de Casteljau split/restrict of a cubic over 4 points × 3 floats. */

/* Control points of the sub-patch over [umin,umax]×[vmin,vmax]. */

static inline float tri_det3(const float a[3], const float b[3],
                             const float c[3]) {
    return a[0] * (b[1] * c[2] - b[2] * c[1]) -
           a[1] * (b[0] * c[2] - b[2] * c[0]) +
           a[2] * (b[0] * c[1] - b[1] * c[0]);
}

/* Newton on (u,v,t): S(u,v) - (org + t*dir) = 0. */
static int tri_bezpatch_newton(const float cp[48], const float *cpx,
                               const float *cpy, const float *cpz,
                               const float *org, const float *dir, float u,
                               float v, float t, float tmin, float best,
                               float *t_out, float *u_out, float *v_out,
                               float cu0, float cu1, float cv0, float cv1) {
#if LRT_TRI_PATCH_EVAL_SVE
    (void)cp;
#else
    (void)cpx; (void)cpy; (void)cpz;
#endif
    /* Cell-bounded, damped Newton: steps are limited to one cell size and the
     * iterate is kept within the cell (+ half a cell); a root is reported only
     * inside that window. An undamped step near a grazing root could jump far
     * away (one test ray went from the corner cell to (0.71, -0.41)) and the
     * cell's own root was lost; the driver refines a cell whose Newton fails
     * (formal/tools/primhitcheck.c, exact-root adjudication). */
    const float hu = cu1 - cu0, hv = cv1 - cv0;
    const float ulo = cu0 - 0.5f * hu, uhi = cu1 + 0.5f * hu;
    const float vlo = cv0 - 0.5f * hv, vhi = cv1 + 0.5f * hv;
    for (int it = 0; it < 12; it++) {
        float S[3], du[3], dv[3];
        TRI_BEZ_EVAL(cp, cpx, cpy, cpz, u, v, S, du, dv);
        float R[3] = {S[0] - org[0] - t * dir[0], S[1] - org[1] - t * dir[1],
                      S[2] - org[2] - t * dir[2]};
        /* Converged on the residual of THIS (u,v,t), which is what is returned. (The
         * check used to follow the update and return the post-step point: an
         * ill-conditioned step from a small residual then produced a false hit
         * far off the surface; found by formal/tools/primhitcheck.c.) */
        float rr = sqrtf(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
        float sl = sqrtf(S[0] * S[0] + S[1] * S[1] + S[2] * S[2]);
        if (rr < 1e-5f * (1.0f + sl)) {
            /* one more step, kept only if its own residual is smaller */
            float nd0[3] = {-dir[0], -dir[1], -dir[2]};
            float dt0 = tri_det3(du, dv, nd0);
            if (!(dt0 > -1e-20f && dt0 < 1e-20f)) {
                float iv = 1.0f / dt0;
                float un = u - tri_det3(R, dv, nd0) * iv, vn = v - tri_det3(du, R, nd0) * iv,
                      tn = t - tri_det3(du, dv, R) * iv;
                float S2[3], du2[3], dv2[3];
                TRI_BEZ_EVAL(cp, cpx, cpy, cpz, un, vn, S2, du2, dv2);
                float R2[3] = {S2[0] - org[0] - tn * dir[0], S2[1] - org[1] - tn * dir[1],
                               S2[2] - org[2] - tn * dir[2]};
                if (sqrtf(R2[0] * R2[0] + R2[1] * R2[1] + R2[2] * R2[2]) < rr) {
                    u = un; v = vn; t = tn;
                }
            }
            if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f && t >= tmin &&
                t < best && u >= ulo && u <= uhi && v >= vlo && v <= vhi) {
                *t_out = t;
                *u_out = u;
                *v_out = v;
                return 1;
            }
            /* 2: converged to a root INSIDE the patch domain and this cell's
             * window, only outside [tmin, best): refining cannot find a nearer
             * root there. A root of the extended surface outside [0,1]^2 is
             * NOT settled (a different in-domain root can sit right next to
             * it), so that returns 0 and the driver refines. */
            return (u >= ulo && u <= uhi && v >= vlo && v <= vhi && u >= 0.0f &&
                    u <= 1.0f && v >= 0.0f && v <= 1.0f) ? 2 : 0;
        }
        float ndir[3] = {-dir[0], -dir[1], -dir[2]};
        float det = tri_det3(du, dv, ndir);
        if (det > -1e-20f && det < 1e-20f) return 0;
        float inv = 1.0f / det;
        float d0 = tri_det3(R, dv, ndir) * inv;
        float d1 = tri_det3(du, R, ndir) * inv;
        float d2 = tri_det3(du, dv, R) * inv;
        float sc = 1.0f;
        if (fabsf(d0) > hu) sc = hu / fabsf(d0);
        if (fabsf(d1) * sc > hv) sc = hv / fabsf(d1);
        u -= sc * d0;
        v -= sc * d1;
        t -= sc * d2;
        u = u < ulo ? ulo : (u > uhi ? uhi : u);
        v = v < vlo ? vlo : (v > vhi ? vhi : v);
    }
    return 0;
}

/* Split a bicubic (nc = 3) or homogeneous rational (nc = 4) Bezier patch at
 * the parameter midpoint in u and in v (de Casteljau, t = 1/2): out[2a+b] is
 * the child over u-half a, v-half b. The adaptive patch drivers carry each
 * cell's control net on their stack and split it, instead of re-deriving every
 * cell from the root net (that re-derivation was ~55% of patch trace time). */
static void tri_patch_split4(const float *cp, int nc, float out[4][64]) {
    float L[64], R[64];
    for (int j = 0; j < 4; j++) /* rows: split in u */
        for (int c = 0; c < nc; c++) {
            float P0 = cp[(j * 4 + 0) * nc + c], P1 = cp[(j * 4 + 1) * nc + c],
                  P2 = cp[(j * 4 + 2) * nc + c], P3 = cp[(j * 4 + 3) * nc + c];
            float ab = 0.5f * (P0 + P1), bc = 0.5f * (P1 + P2), cd = 0.5f * (P2 + P3);
            float abc = 0.5f * (ab + bc), bcd = 0.5f * (bc + cd), m = 0.5f * (abc + bcd);
            L[(j * 4 + 0) * nc + c] = P0; L[(j * 4 + 1) * nc + c] = ab;
            L[(j * 4 + 2) * nc + c] = abc; L[(j * 4 + 3) * nc + c] = m;
            R[(j * 4 + 0) * nc + c] = m; R[(j * 4 + 1) * nc + c] = bcd;
            R[(j * 4 + 2) * nc + c] = cd; R[(j * 4 + 3) * nc + c] = P3;
        }
    for (int a = 0; a < 2; a++) {
        const float *H = a ? R : L;
        for (int i = 0; i < 4; i++) /* columns: split in v */
            for (int c = 0; c < nc; c++) {
                float P0 = H[(0 * 4 + i) * nc + c], P1 = H[(1 * 4 + i) * nc + c],
                      P2 = H[(2 * 4 + i) * nc + c], P3 = H[(3 * 4 + i) * nc + c];
                float ab = 0.5f * (P0 + P1), bc = 0.5f * (P1 + P2), cd = 0.5f * (P2 + P3);
                float abc = 0.5f * (ab + bc), bcd = 0.5f * (bc + cd), m = 0.5f * (abc + bcd);
                float *B0 = out[2 * a + 0], *B1 = out[2 * a + 1];
                B0[(0 * 4 + i) * nc + c] = P0; B0[(1 * 4 + i) * nc + c] = ab;
                B0[(2 * 4 + i) * nc + c] = abc; B0[(3 * 4 + i) * nc + c] = m;
                B1[(0 * 4 + i) * nc + c] = m; B1[(1 * 4 + i) * nc + c] = bcd;
                B1[(2 * 4 + i) * nc + c] = cd; B1[(3 * 4 + i) * nc + c] = P3;
            }
    }
}

static int tri_bezpatch_isect_one(const float cp[48], const tri_ray_ctx *rc,
                                  float best_t, float *t_out, float *u_out,
                                  float *v_out) {
    enum { BEZPATCH_MAXDEPTH = 4, BEZPATCH_REFINE = 7 }; /* refine a cell whose Newton fails */
    struct {
        float u0, u1, v0, v1;
        int depth;
        float sub[48]; /* this cell's control net */
    } stk[4 * BEZPATCH_REFINE + 4];
    int sp = 0;
    stk[sp].u0 = 0.0f; stk[sp].u1 = 1.0f; stk[sp].v0 = 0.0f; stk[sp].v1 = 1.0f;
    stk[sp].depth = 0;
    memcpy(stk[sp].sub, cp, sizeof(float) * 48);
    sp++;
    float best = best_t;
    int hit = 0;
    /* SoA control points for the SVE eval (transpose once per patch; all eval
     * calls below reuse the full patch cp with global (u,v)). */
    const float *cpx = NULL, *cpy = NULL, *cpz = NULL;
#if LRT_TRI_PATCH_EVAL_SVE
    float cx[16], cy[16], cz[16];
    for (int k = 0; k < 16; k++) {
        cx[k] = cp[k * 3 + 0]; cy[k] = cp[k * 3 + 1]; cz[k] = cp[k * 3 + 2];
    }
    cpx = cx; cpy = cy; cpz = cz;
#endif
    while (sp > 0) {
        sp--;
        float u0 = stk[sp].u0, u1 = stk[sp].u1, v0 = stk[sp].v0, v1 = stk[sp].v1;
        int depth = stk[sp].depth;
        float sub[48];
        memcpy(sub, stk[sp].sub, sizeof sub);
        /* conservative AABB = control hull of the sub-patch, widened by 16u
         * for the rounding of the repeated midpoint splits */
        float lo[3] = {sub[0], sub[1], sub[2]}, hi[3] = {sub[0], sub[1], sub[2]};
        for (int k = 1; k < 16; k++)
            for (int a = 0; a < 3; a++) {
                float c = sub[k * 3 + a];
                if (c < lo[a]) lo[a] = c;
                if (c > hi[a]) hi[a] = c;
            }
        for (int a = 0; a < 3; a++) {
            lo[a] -= fabsf(lo[a]) * 0x1p-20f + 1e-30f;
            hi[a] += fabsf(hi[a]) * 0x1p-20f + 1e-30f;
        }
        /* ray/AABB slab test (clamped to [tmin, best]) */
        float tn = rc->tmin, tf = best;
        int miss = 0;
        for (int a = 0; a < 3; a++) {
            float t0 = (lo[a] - rc->org[a]) * rc->invd[a];
            float t1 = (hi[a] - rc->org[a]) * rc->invd[a];
            float lo_t = t0 < t1 ? t0 : t1, hi_t = t0 < t1 ? t1 : t0;
            if (lo_t > tn) tn = lo_t;
            if (hi_t < tf) tf = hi_t;
            if (tn > tf) { miss = 1; break; }
        }
        if (miss) continue;
        if (depth >= BEZPATCH_MAXDEPTH) {
            float uc = 0.5f * (u0 + u1), vc = 0.5f * (v0 + v1);
            float S[3], du[3], dv[3];
            TRI_BEZ_EVAL(cp, cpx, cpy, cpz, uc, vc, S, du, dv);
            float ddot = rc->dir[0] * rc->dir[0] + rc->dir[1] * rc->dir[1] +
                         rc->dir[2] * rc->dir[2];
            float t0 = ((S[0] - rc->org[0]) * rc->dir[0] +
                        (S[1] - rc->org[1]) * rc->dir[1] +
                        (S[2] - rc->org[2]) * rc->dir[2]) /
                       (ddot > 1e-20f ? ddot : 1e-20f);
            float th, uh, vh;
            int nr = tri_bezpatch_newton(cp, cpx, cpy, cpz, rc->org, rc->dir, uc, vc,
                                         t0, rc->tmin, best, &th, &uh, &vh, u0, u1, v0, v1);
            if (nr == 1) {
                best = th;
                *t_out = th;
                *u_out = uh;
                *v_out = vh;
                hit = 1;
                /* A nearer second root in this cell needs the surface to fold
                 * against the ray here (n.dir changes sign: a silhouette). Then
                 * also search the children (with the new best) instead of
                 * trusting whichever root Newton reached. */
                if (depth < BEZPATCH_REFINE) {
                    int pos = 0, neg = 0;
                    const float cu[5] = {u0, u1, u0, u1, 0.5f * (u0 + u1)};
                    const float cvv[5] = {v0, v0, v1, v1, 0.5f * (v0 + v1)};
                    for (int q = 0; q < 5; q++) {
                        float Sq[3], dq[3], eq[3];
                        TRI_BEZ_EVAL(cp, cpx, cpy, cpz, cu[q], cvv[q], Sq, dq, eq);
                        float nx = dq[1] * eq[2] - dq[2] * eq[1], ny = dq[2] * eq[0] - dq[0] * eq[2],
                              nz = dq[0] * eq[1] - dq[1] * eq[0];
                        float nd = nx * rc->dir[0] + ny * rc->dir[1] + nz * rc->dir[2];
                        if (nd > 0.0f) pos = 1; else neg = 1;
                    }
                    if (!(pos && neg)) continue;
                } else {
                    continue;
                }
            } else if (nr == 2 || depth >= BEZPATCH_REFINE) {
                continue;
            }
            /* Newton failed (or a silhouette cell): refine it */
        }
        float um = 0.5f * (u0 + u1), vm = 0.5f * (v0 + v1);
        const float uu[2][2] = {{u0, um}, {um, u1}};
        const float vv[2][2] = {{v0, vm}, {vm, v1}};
        float kids[4][64];
        tri_patch_split4(sub, 3, kids);
        for (int a = 0; a < 2; a++)
            for (int b = 0; b < 2; b++) {
                stk[sp].u0 = uu[a][0]; stk[sp].u1 = uu[a][1];
                stk[sp].v0 = vv[b][0]; stk[sp].v1 = vv[b][1];
                stk[sp].depth = depth + 1;
                memcpy(stk[sp].sub, kids[2 * a + b], sizeof(float) * 48);
                sp++;
            }
    }
    return hit;
}

static inline void tri_bezpatch4_isect(const lrt_bezpatch4 *blk,
                                       const tri_ray_ctx *rc, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float cp[48];
        for (int c = 0; c < 48; c++) cp[c] = blk->cp[c][lane];
        float t, u, v;
        if (tri_bezpatch_isect_one(cp, rc, *best_t, &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* ---- Rational bicubic Bézier (NURBS) patch ------------------------------
 * cp[64] = 16 homogeneous control points, point k = j*4+i, components
 * cp[k*4 + 0..3] = (w*x, w*y, w*z, w). */

/* S(u,v) + partials via perspective divide of the homogeneous bicubic. */
static inline void tri_rbezpatch_eval(const float cp[64], float u, float v,
                                      float S[3], float dSdu[3], float dSdv[3]) {
    float N[4], Nu[4], Nv[4];
    for (int axis = 0; axis < 4; axis++) {
        float R[4], dR[4];
        for (int j = 0; j < 4; j++)
            tri_bez_cubic1(cp[(j * 4 + 0) * 4 + axis], cp[(j * 4 + 1) * 4 + axis],
                           cp[(j * 4 + 2) * 4 + axis], cp[(j * 4 + 3) * 4 + axis],
                           u, &R[j], &dR[j]);
        float sv, dsv, su, tmp;
        tri_bez_cubic1(R[0], R[1], R[2], R[3], v, &sv, &dsv);
        tri_bez_cubic1(dR[0], dR[1], dR[2], dR[3], v, &su, &tmp);
        N[axis] = sv;
        Nv[axis] = dsv;
        Nu[axis] = su;
    }
    float w = N[3], iw = 1.0f / w, iw2 = iw * iw;
    for (int k = 0; k < 3; k++) {
        S[k] = N[k] * iw;
        dSdu[k] = (Nu[k] * w - N[k] * Nu[3]) * iw2;
        dSdv[k] = (Nv[k] * w - N[k] * Nv[3]) * iw2;
    }
}

#if LRT_TRI_PATCH_EVAL_SVE
/* SVE rational bicubic eval: 16-lane Bernstein weights (as bezpatch) over the
 * 4 homogeneous components (x,y,z,w in SoA), then the perspective divide +
 * quotient-rule partials in scalar. */
static inline void tri_rbezpatch_eval_sve(const float *cx, const float *cy,
                                          const float *cz, const float *cw,
                                          float u, float v, float S[3],
                                          float dSdu[3], float dSdv[3]) {
    svbool_t pg = svptrue_b32();
    svfloat32_t w, wu, wv;
    tri_bicubic_weights_sve(u, v, &w, &wu, &wv);
    svfloat32_t X = svld1_f32(pg, cx), Y = svld1_f32(pg, cy),
                Z = svld1_f32(pg, cz), W = svld1_f32(pg, cw);
    float N[4], Nu[4], Nv[4];
    N[0] = svaddv_f32(pg, svmul_f32_x(pg, w, X));
    N[1] = svaddv_f32(pg, svmul_f32_x(pg, w, Y));
    N[2] = svaddv_f32(pg, svmul_f32_x(pg, w, Z));
    N[3] = svaddv_f32(pg, svmul_f32_x(pg, w, W));
    Nu[0] = svaddv_f32(pg, svmul_f32_x(pg, wu, X));
    Nu[1] = svaddv_f32(pg, svmul_f32_x(pg, wu, Y));
    Nu[2] = svaddv_f32(pg, svmul_f32_x(pg, wu, Z));
    Nu[3] = svaddv_f32(pg, svmul_f32_x(pg, wu, W));
    Nv[0] = svaddv_f32(pg, svmul_f32_x(pg, wv, X));
    Nv[1] = svaddv_f32(pg, svmul_f32_x(pg, wv, Y));
    Nv[2] = svaddv_f32(pg, svmul_f32_x(pg, wv, Z));
    Nv[3] = svaddv_f32(pg, svmul_f32_x(pg, wv, W));
    float ww = N[3], iw = 1.0f / ww, iw2 = iw * iw;
    for (int k = 0; k < 3; k++) {
        S[k] = N[k] * iw;
        dSdu[k] = (Nu[k] * ww - N[k] * Nu[3]) * iw2;
        dSdv[k] = (Nv[k] * ww - N[k] * Nv[3]) * iw2;
    }
}
#define TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, u, v, S, du, dv) \
    tri_rbezpatch_eval_sve(cx, cy, cz, cw, u, v, S, du, dv)
#else
#define TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, u, v, S, du, dv) \
    tri_rbezpatch_eval(cp, u, v, S, du, dv)
#endif

static int tri_rbezpatch_newton(const float cp[64], const float *cx,
                                const float *cy, const float *cz,
                                const float *cw, const float *org,
                                const float *dir, float u, float v, float t,
                                float tmin, float best, float *t_out,
                                float *u_out, float *v_out, float cu0, float cu1,
                                float cv0, float cv1) {
#if LRT_TRI_PATCH_EVAL_SVE
    (void)cp;
#else
    (void)cx; (void)cy; (void)cz; (void)cw;
#endif
    /* Cell-bounded, damped Newton: steps are limited to one cell size and the
     * iterate is kept within the cell (+ half a cell); a root is reported only
     * inside that window. An undamped step near a grazing root could jump far
     * away (one test ray went from the corner cell to (0.71, -0.41)) and the
     * cell's own root was lost; the driver refines a cell whose Newton fails
     * (formal/tools/primhitcheck.c, exact-root adjudication). */
    const float hu = cu1 - cu0, hv = cv1 - cv0;
    const float ulo = cu0 - 0.5f * hu, uhi = cu1 + 0.5f * hu;
    const float vlo = cv0 - 0.5f * hv, vhi = cv1 + 0.5f * hv;
    for (int it = 0; it < 12; it++) {
        float S[3], du[3], dv[3];
        TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, u, v, S, du, dv);
        float R[3] = {S[0] - org[0] - t * dir[0], S[1] - org[1] - t * dir[1],
                      S[2] - org[2] - t * dir[2]};
        /* Converged on the residual of THIS (u,v,t), which is what is returned. (The
         * check used to follow the update and return the post-step point: an
         * ill-conditioned step from a small residual then produced a false hit
         * far off the surface; found by formal/tools/primhitcheck.c.) */
        float rr = sqrtf(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
        float sl = sqrtf(S[0] * S[0] + S[1] * S[1] + S[2] * S[2]);
        if (rr < 1e-5f * (1.0f + sl)) {
            /* one more step, kept only if its own residual is smaller */
            float nd0[3] = {-dir[0], -dir[1], -dir[2]};
            float dt0 = tri_det3(du, dv, nd0);
            if (!(dt0 > -1e-20f && dt0 < 1e-20f)) {
                float iv = 1.0f / dt0;
                float un = u - tri_det3(R, dv, nd0) * iv, vn = v - tri_det3(du, R, nd0) * iv,
                      tn = t - tri_det3(du, dv, R) * iv;
                float S2[3], du2[3], dv2[3];
                TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, un, vn, S2, du2, dv2);
                float R2[3] = {S2[0] - org[0] - tn * dir[0], S2[1] - org[1] - tn * dir[1],
                               S2[2] - org[2] - tn * dir[2]};
                if (sqrtf(R2[0] * R2[0] + R2[1] * R2[1] + R2[2] * R2[2]) < rr) {
                    u = un; v = vn; t = tn;
                }
            }
            if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f && t >= tmin &&
                t < best && u >= ulo && u <= uhi && v >= vlo && v <= vhi) {
                *t_out = t; *u_out = u; *v_out = v;
                return 1;
            }
            /* 2: converged to a root INSIDE the patch domain and this cell's
             * window, only outside [tmin, best): refining cannot find a nearer
             * root there. A root of the extended surface outside [0,1]^2 is
             * NOT settled (a different in-domain root can sit right next to
             * it), so that returns 0 and the driver refines. */
            return (u >= ulo && u <= uhi && v >= vlo && v <= vhi && u >= 0.0f &&
                    u <= 1.0f && v >= 0.0f && v <= 1.0f) ? 2 : 0;
        }
        float ndir[3] = {-dir[0], -dir[1], -dir[2]};
        float det = tri_det3(du, dv, ndir);
        if (det > -1e-20f && det < 1e-20f) return 0;
        float inv = 1.0f / det;
        float d0 = tri_det3(R, dv, ndir) * inv;
        float d1 = tri_det3(du, R, ndir) * inv;
        float d2 = tri_det3(du, dv, R) * inv;
        float sc = 1.0f;
        if (fabsf(d0) > hu) sc = hu / fabsf(d0);
        if (fabsf(d1) * sc > hv) sc = hv / fabsf(d1);
        u -= sc * d0;
        v -= sc * d1;
        t -= sc * d2;
        u = u < ulo ? ulo : (u > uhi ? uhi : u);
        v = v < vlo ? vlo : (v > vhi ? vhi : v);
    }
    return 0;
}

/* Even-odd point-in-trim-region test in (u,v) parameter space. loop_off has
 * nloops+1 prefix offsets into pts (2 floats per point); each loop is a closed
 * polyline. Visible (untrimmed) iff the crossing count is odd. nloops==0 =>
 * fully visible. */
static int tri_trim_inside(const uint32_t *loop_off, const float *pts,
                           uint32_t nloops, float u, float v) {
    if (nloops == 0 || !loop_off || !pts) return 1;
    int cross = 0;
    for (uint32_t L = 0; L < nloops; L++) {
        uint32_t a = loop_off[L], b = loop_off[L + 1];
        uint32_t np = b - a;
        if (np < 3) continue;
        for (uint32_t i = 0; i < np; i++) {
            uint32_t j = (i + 1 == np) ? 0 : i + 1;
            float ui = pts[(a + i) * 2 + 0], vi = pts[(a + i) * 2 + 1];
            float uj = pts[(a + j) * 2 + 0], vj = pts[(a + j) * 2 + 1];
            if ((vi > v) != (vj > v)) {
                float ut = ui + (v - vi) / (vj - vi) * (uj - ui);
                if (u < ut) cross ^= 1;
            }
        }
    }
    return cross; /* 1 = inside (visible), 0 = trimmed */
}

static int tri_rbezpatch_isect_one(const float cp[64], const float dom[4],
                                   const tri_ray_ctx *rc, float best_t,
                                   const uint32_t *trim_off, const float *trim_pts,
                                   uint32_t trim_nloops, float *t_out,
                                   float *u_out, float *v_out) {
    enum { RBEZ_MAXDEPTH = 4, RBEZ_REFINE = 7 }; /* refine a cell whose Newton fails */
    struct { float u0, u1, v0, v1; int depth; float sub[64]; } stk[4 * RBEZ_REFINE + 4];
    int sp = 0;
    stk[sp].u0 = 0.0f; stk[sp].u1 = 1.0f; stk[sp].v0 = 0.0f; stk[sp].v1 = 1.0f;
    stk[sp].depth = 0;
    memcpy(stk[sp].sub, cp, sizeof(float) * 64);
    sp++;
    float best = best_t;
    int hit = 0;
    /* SoA homogeneous control points for the SVE eval (transpose once). */
    const float *cx = NULL, *cy = NULL, *cz = NULL, *cw = NULL;
#if LRT_TRI_PATCH_EVAL_SVE
    float cxa[16], cya[16], cza[16], cwa[16];
    for (int k = 0; k < 16; k++) {
        cxa[k] = cp[k * 4 + 0]; cya[k] = cp[k * 4 + 1];
        cza[k] = cp[k * 4 + 2]; cwa[k] = cp[k * 4 + 3];
    }
    cx = cxa; cy = cya; cz = cza; cw = cwa;
#endif
    while (sp > 0) {
        sp--;
        float u0 = stk[sp].u0, u1 = stk[sp].u1, v0 = stk[sp].v0, v1 = stk[sp].v1;
        int depth = stk[sp].depth;
        float sub[64];
        memcpy(sub, stk[sp].sub, sizeof sub);
        float lo[3], hi[3];
        for (int a = 0; a < 3; a++) {
            float p = sub[a] / sub[3];
            lo[a] = hi[a] = p;
        }
        for (int k = 1; k < 16; k++) {
            float iw = 1.0f / sub[k * 4 + 3];
            for (int a = 0; a < 3; a++) {
                float p = sub[k * 4 + a] * iw;
                if (p < lo[a]) lo[a] = p;
                if (p > hi[a]) hi[a] = p;
            }
        }
#ifdef LRT_TRI_LEAF_BOX_EXACT
        /* Hot path (every subdivision step), so not the exact per-point
         * tri_box_div_lo/hi: each fl(x * fl(1/w)) is within ~2u of x/w, so
         * widening the finished bounds by 8u of their magnitude (+ a tiny
         * absolute term for subnormals) is conservative and costs 6 ops. */
        for (int a = 0; a < 3; a++) {
            lo[a] -= fabsf(lo[a]) * 0x1p-20f + 1e-30f;
            hi[a] += fabsf(hi[a]) * 0x1p-20f + 1e-30f;
        }
#endif
        float tn = rc->tmin, tf = best;
        int miss = 0;
        for (int a = 0; a < 3; a++) {
            float t0 = (lo[a] - rc->org[a]) * rc->invd[a];
            float t1 = (hi[a] - rc->org[a]) * rc->invd[a];
            float lt = t0 < t1 ? t0 : t1, ht = t0 < t1 ? t1 : t0;
            if (lt > tn) tn = lt;
            if (ht < tf) tf = ht;
            if (tn > tf) { miss = 1; break; }
        }
        if (miss) continue;
        if (depth >= RBEZ_MAXDEPTH) {
            float uc = 0.5f * (u0 + u1), vc = 0.5f * (v0 + v1);
            float S[3], du[3], dv[3];
            TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, uc, vc, S, du, dv);
            float ddot = rc->dir[0] * rc->dir[0] + rc->dir[1] * rc->dir[1] +
                         rc->dir[2] * rc->dir[2];
            float t0 = ((S[0] - rc->org[0]) * rc->dir[0] +
                        (S[1] - rc->org[1]) * rc->dir[1] +
                        (S[2] - rc->org[2]) * rc->dir[2]) /
                       (ddot > 1e-20f ? ddot : 1e-20f);
            float th, uh, vh;
            int nh = tri_rbezpatch_newton(cp, cx, cy, cz, cw, rc->org, rc->dir, uc, vc,
                                          t0, rc->tmin, best, &th, &uh, &vh, u0, u1, v0, v1);
            if (nh == 1) {
                float gu = dom[0] + uh * (dom[1] - dom[0]); /* local -> global */
                float gv = dom[2] + vh * (dom[3] - dom[2]);
                /* trimmed hits are rejected; keep searching for the nearest
                 * untrimmed one (best is not advanced for trimmed). */
                if (tri_trim_inside(trim_off, trim_pts, trim_nloops, gu, gv)) {
                    best = th;
                    *t_out = th;
                    *u_out = gu;
                    *v_out = gv;
                    hit = 1;
                }
            }
            if (nh == 1 && depth < RBEZ_REFINE) {
                /* silhouette inside the cell -> a nearer root may exist: search
                 * the children too (see tri_bezpatch_isect_one) */
                int pos = 0, neg = 0;
                const float cu[5] = {u0, u1, u0, u1, 0.5f * (u0 + u1)};
                const float cvv[5] = {v0, v0, v1, v1, 0.5f * (v0 + v1)};
                for (int q = 0; q < 5; q++) {
                    float Sq[3], dq[3], eq[3];
                    TRI_RBEZ_EVAL(cp, cx, cy, cz, cw, cu[q], cvv[q], Sq, dq, eq);
                    float nx = dq[1] * eq[2] - dq[2] * eq[1], ny = dq[2] * eq[0] - dq[0] * eq[2],
                          nz = dq[0] * eq[1] - dq[1] * eq[0];
                    float nd = nx * rc->dir[0] + ny * rc->dir[1] + nz * rc->dir[2];
                    if (nd > 0.0f) pos = 1; else neg = 1;
                }
                if (pos && neg) nh = 0; /* fall through to refinement */
            }
            if (nh == 2 || (nh == 1) || depth >= RBEZ_REFINE) continue;
            /* Newton failed (or a silhouette cell): refine it */
        }
        float um = 0.5f * (u0 + u1), vm = 0.5f * (v0 + v1);
        const float uu[2][2] = {{u0, um}, {um, u1}};
        const float vv[2][2] = {{v0, vm}, {vm, v1}};
        float kids[4][64];
        tri_patch_split4(sub, 4, kids);
        for (int a = 0; a < 2; a++)
            for (int b = 0; b < 2; b++) {
                stk[sp].u0 = uu[a][0]; stk[sp].u1 = uu[a][1];
                stk[sp].v0 = vv[b][0]; stk[sp].v1 = vv[b][1];
                stk[sp].depth = depth + 1;
                memcpy(stk[sp].sub, kids[2 * a + b], sizeof(float) * 64);
                sp++;
            }
    }
    return hit;
}

static inline void tri_rbezpatch4_isect(const lrt_rbezpatch4 *blk,
                                        const tri_ray_ctx *rc, float *best_t,
                                        float *best_u, float *best_v,
                                        uint32_t *best_prim,
                                        const uint32_t *trim_off,
                                        const float *trim_pts,
                                        uint32_t trim_nloops) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float cp[64], dom[4];
        for (int c = 0; c < 64; c++) cp[c] = blk->cp[c][lane];
        for (int d = 0; d < 4; d++) dom[d] = blk->dom[d][lane];
        float t, u, v;
        if (tri_rbezpatch_isect_one(cp, dom, rc, *best_t, trim_off, trim_pts,
                                    trim_nloops, &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = blk->prim[lane];
        }
    }
}

/* c2lean-verified branch-free cores of tri_sdf_eval (Tier 1 c2lean expansion).
 * Each is straight-line fp32 with sqrtf/fabsf and the already-translated
 * tri_minf/tri_maxf, so the c2lean bridge
 * translates it and Ref.{sdfSphere,sdfBox,sdfTorus} refine it bit-for-bit. */
static inline float tri_sdf_sphere_core(float px, float py, float pz, float r) {
    return sqrtf(px * px + py * py + pz * pz) - r;
}

static inline float tri_sdf_box_core(float px, float py, float pz,
                                     float ex, float ey, float ez) {
    float qx = fabsf(px) - ex, qy = fabsf(py) - ey, qz = fabsf(pz) - ez;
    float mx = tri_maxf(qx, 0.0f), my = tri_maxf(qy, 0.0f),
          mz = tri_maxf(qz, 0.0f);
    float outside = sqrtf(mx * mx + my * my + mz * mz);
    float inside = tri_minf(tri_maxf(qx, tri_maxf(qy, qz)), 0.0f);
    return outside + inside;
}

static inline float tri_sdf_torus_core(float px, float py, float pz,
                                       float major, float minor) {
    float lxz = sqrtf(px * px + pz * pz) - major;
    return sqrtf(lxz * lxz + py * py) - minor;
}

/* Built-in implicit distance field in object space (p = world - center). */
static inline float tri_sdf_eval(uint32_t type, float px, float py, float pz,
                                 float p0, float p1, float p2) {
    if (type == TRI_SDF_SPHERE) return tri_sdf_sphere_core(px, py, pz, p0);
    if (type == TRI_SDF_BOX) return tri_sdf_box_core(px, py, pz, p0, p1, p2);
    /* torus (axis y): p0 = major R, p1 = minor r */
    return tri_sdf_torus_core(px, py, pz, p0, p1);
}

/* Sphere-trace one built-in SDF prim; clips the march to its bounding sphere. */
static inline int tri_sdf_isect_one(const tri_ray_ctx *rc, float best_t,
                                    float cx, float cy, float cz, float brad,
                                    uint32_t type, float p0, float p1, float p2,
                                    float *t_out) {
    float dx = rc->dir[0], dy = rc->dir[1], dz = rc->dir[2];
    float dOdO = dx * dx + dy * dy + dz * dz;
    if (dOdO <= 1e-20f || brad <= 0.0f) return 0;
    float ocx = rc->org[0] - cx, ocy = rc->org[1] - cy, ocz = rc->org[2] - cz;
    float b = ocx * dx + ocy * dy + ocz * dz;
    float c = ocx * ocx + ocy * ocy + ocz * ocz - brad * brad;
    float disc = b * b - dOdO * c;
    if (disc < 0.0f) return 0;
    float sq = sqrtf(disc), inv = 1.0f / dOdO;
    float t0 = (-b - sq) * inv, t1 = (-b + sq) * inv;
    float tlo = rc->tmin > t0 ? rc->tmin : t0;
    float thi = best_t < t1 ? best_t : t1;
    if (tlo >= thi) return 0;
    float invdl = 1.0f / sqrtf(dOdO);
    float t = tlo;
    for (int i = 0; i < 128; i++) {
        float px = rc->org[0] + t * dx - cx, py = rc->org[1] + t * dy - cy,
              pz = rc->org[2] + t * dz - cz;
        float d = tri_sdf_eval(type, px, py, pz, p0, p1, p2);
        if (d < 1e-4f) {
            *t_out = t;
            return 1;
        }
        t += d * invdl;
        if (t >= thi) break;
    }
    return 0;
}

static inline void tri_sdf4_isect(const lrt_sdf4 *blk, const tri_ray_ctx *rc,
                                  float *best_t, float *best_u, float *best_v,
                                  uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
        float t;
        if (tri_sdf_isect_one(rc, *best_t, blk->cx[lane], blk->cy[lane],
                              blk->cz[lane], blk->brad[lane], blk->type[lane],
                              blk->p0[lane], blk->p1[lane], blk->p2[lane], &t)) {
            *best_t = t;
            *best_u = 0.0f;
            *best_v = 0.0f;
            *best_prim = blk->prim[lane];
        }
    }
}

/* Generic-width scalar traversal. */
static int tri_intersect_scalar(const lrt_tri_scene *s, const lrt_ray *ray,
                                lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_cubic_ray cr;
    cr.ready = 0;
#ifdef LRT_TRI_EXACT_NEAREST
    tri_exn_ctx xc;
    tri_exn_setup(s, &rc, &xc);
#endif
    float best_t = ray->tmax;
    float best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    const int width = s->layout;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            if (s->curve) {
                const lrt_crv4 *blocks = (const lrt_crv4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_crv4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                   &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RLSHARED) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                for (uint32_t b = 0; b < nblk; b++)
                    tri_shared4_isect(s, ids + b * 4u, &rc, &best_t, &best_u,
                                      &best_prim);
                continue;
            }
            if (s->prim_kind == TRI_PRIM_CUBICSPAN) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                if (!cr.ready) tri_cubic_ray_setup(&rc, &cr);
                tri_cubic_leaf_isect(s, ids, nblk, &rc, &cr, &best_t, &best_u,
                                     &best_prim);
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RLCURVE) {
                const lrt_rlc4 *blocks = (const lrt_rlc4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_rlc4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                   &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_POINT) {
                const lrt_point4 *blocks = (const lrt_point4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_point4_isect(&blocks[blk0 + b], &rc, s->point_type,
                                     &best_t, &best_u, &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_FLATCURVE) {
                const lrt_flat4 *blocks = (const lrt_flat4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_flat4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                    &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BEZCURVE) {
                const lrt_bez4 *blocks = (const lrt_bez4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_bez4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                   &best_prim, 0);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RIBBON) {
                const lrt_ribbon4 *blocks = (const lrt_ribbon4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_ribbon4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                      &best_v, &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RFRIBBON) {
                const lrt_rfribbon4 *blocks = (const lrt_rfribbon4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_rfribbon4_isect(&blocks[blk0 + b], &rc, &best_t,
                                        &best_u, &best_v, &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RIBBON3) {
                const lrt_ribbon3_4 *blocks = (const lrt_ribbon3_4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    tri_ribbon3_4_isect(&blocks[blk0 + b], &rc, &best_t,
                                        &best_u, &best_v, &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_QUAD ||
                s->prim_kind == TRI_PRIM_TETRA) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_quad4 *blk = (const lrt_quad4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    if (s->prim_kind == TRI_PRIM_QUAD)
                        tri_quad4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                        &best_prim);
                    else
                        tri_tetra4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                         &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BILINEAR) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_quad4 *blk = (const lrt_quad4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    tri_bilin4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                     &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BEZPATCH) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_bezpatch4 *blk = (const lrt_bezpatch4 *)
                        tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
                    tri_bezpatch4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                        &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RBEZPATCH ||
                s->prim_kind == TRI_PRIM_TRIMNURBS) {
                const uint32_t *toff = NULL;
                const float *tpts = NULL;
                uint32_t tnl = 0;
                if (s->prim_kind == TRI_PRIM_TRIMNURBS) {
                    toff = s->trim_loop_off; tpts = s->trim_pts;
                    tnl = s->trim_nloops;
                }
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_rbezpatch4 *blk = (const lrt_rbezpatch4 *)
                        tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
                    tri_rbezpatch4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                         &best_prim, toff, tpts, tnl);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_SDF) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_sdf4 *blk = (const lrt_sdf4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    tri_sdf4_isect(blk, &rc, &best_t, &best_u, &best_v,
                                   &best_prim);
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_SPHERE) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                    const uint32_t *ids = (const uint32_t *)(f + 4 * width);
                    for (int lane = 0; lane < width; lane++) {
                        if (ids[lane] == LRT_TRI_NO_HIT) continue;
                        float t, u, v;
                        if (tri_sph_isect_lane(f, width, lane, &rc, best_t, &t,
                                               &u, &v)) {
                            best_t = t;
                            best_u = u;
                            best_v = v;
                            best_prim = ids[lane];
                        }
                    }
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_USER) {
                const lrt_user4 *blocks = (const lrt_user4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_user4 *blk = &blocks[blk0 + b];
                    for (int lane = 0; lane < 4; lane++) {
                        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
                        float tn;
                        if (!tri_slab_scalar(blk->lo_x, blk->lo_y, blk->lo_z,
                                             blk->hi_x, blk->hi_y, blk->hi_z,
                                             lane, &rc, best_t, &tn))
                            continue;
                        lrt_ray q = {{rc.org[0], rc.org[1], rc.org[2]},
                                     ray->tmin,
                                     {rc.dir[0], rc.dir[1], rc.dir[2]},
                                     best_t};
                        float t, u, v;
                        if (s->user_isect(&q, blk->prim[lane], s->user_ptr, &t,
                                          &u, &v) &&
                            t >= ray->tmin && t < best_t) {
                            best_t = t;
                            best_u = u;
                            best_v = v;
                            best_prim = blk->prim[lane];
                        }
                    }
                }
                continue;
            }
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float t, u, v;
                    if (tri_isect_lane_s(s, f, width, lane, &rc, best_t, &t, &u, &v)) {
                        best_t = t;
                        best_u = u;
                        best_v = v;
                        best_prim = ids[lane];
                    }
                }
            }
            continue;
        }

        const float *lo_x, *lo_y, *lo_z, *hi_x, *hi_y, *hi_z;
        const uint32_t *child;
        int nchildren;
        float dec[48]; /* decode buffer for quantized nodes */
        if (width == 4) {
            const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
            lo_x = n->lo_x; lo_y = n->lo_y; lo_z = n->lo_z;
            hi_x = n->hi_x; hi_y = n->hi_y; hi_z = n->hi_z;
            child = n->child;
            nchildren = (int)n->nchildren;
        } else if (s->quantized) {
            const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(e.ref)];
            tri_bvh8q_decode(n, dec, dec + 8, dec + 16, dec + 24, dec + 32,
                             dec + 40);
            lo_x = dec; lo_y = dec + 8; lo_z = dec + 16;
            hi_x = dec + 24; hi_y = dec + 32; hi_z = dec + 40;
            child = n->child;
            nchildren = (int)n->nchildren;
        } else {
            const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(e.ref)];
            lo_x = n->lo_x; lo_y = n->lo_y; lo_z = n->lo_z;
            hi_x = n->hi_x; hi_y = n->hi_y; hi_z = n->hi_z;
            child = n->child;
            nchildren = (int)n->nchildren;
        }

        /* Test children, then push hits sorted far-to-near so the nearest is
         * popped first. */
        uint32_t hit_ref[8];
        float hit_tnear[8];
        int nhit = 0;
        for (int i = 0; i < nchildren; i++) {
            float tnear;
            if (tri_slab_scalar(lo_x, lo_y, lo_z, hi_x, hi_y, hi_z, i, &rc,
                                TRI_CULL_T(best_t, ray->tmax), &tnear)) {
#ifdef LRT_TRI_EXACT_NEAREST
                tnear = TRI_EXN_KEY(&xc, lo_x, lo_y, lo_z, hi_x, hi_y, hi_z, i, rc.tmin);
#else
                tnear = TRI_PUSH_TN(tnear, rc.tmin);
#endif
                /* insertion: keep ascending tnear */
                int j = nhit++;
                while (j > 0 && hit_tnear[j - 1] > tnear) {
                    hit_tnear[j] = hit_tnear[j - 1];
                    hit_ref[j] = hit_ref[j - 1];
                    j--;
                }
                hit_tnear[j] = tnear;
                hit_ref[j] = child[i];
            }
        }
        if (sp + nhit > TRI_STACK_SIZE) return 0; /* cannot happen: depth-capped */
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tnear[i];
            sp++;
        }
    }

    if (s->line_pts && best_prim != LRT_TRI_NO_HIT)
        best_prim = tri_shared_prim(s, best_prim);
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_scalar(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_cubic_ray cr;
    cr.ready = 0;
    const float t_max = ray->tmax;
    const int width = s->layout;

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            if (s->curve) {
                const lrt_crv4 *blocks = (const lrt_crv4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_crv4_isect(&blocks[blk0 + b], &rc, &t, &u, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RLSHARED) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_shared4_isect(s, ids + b * 4u, &rc, &t, &u, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_CUBICSPAN) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                if (!cr.ready) tri_cubic_ray_setup(&rc, &cr);
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                tri_cubic_leaf_isect(s, ids, nblk, &rc, &cr, &t, &u, &prim);
                if (prim != LRT_TRI_NO_HIT) return 1;
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RLCURVE) {
                const lrt_rlc4 *blocks = (const lrt_rlc4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_rlc4_isect(&blocks[blk0 + b], &rc, &t, &u, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_POINT) {
                const lrt_point4 *blocks = (const lrt_point4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_point4_isect(&blocks[blk0 + b], &rc, s->point_type, &t,
                                     &u, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_FLATCURVE) {
                const lrt_flat4 *blocks = (const lrt_flat4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_flat4_isect(&blocks[blk0 + b], &rc, &t, &u, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BEZCURVE) {
                const lrt_bez4 *blocks = (const lrt_bez4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_bez4_isect(&blocks[blk0 + b], &rc, &t, &u, &prim, 1);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RIBBON) {
                const lrt_ribbon4 *blocks = (const lrt_ribbon4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_ribbon4_isect(&blocks[blk0 + b], &rc, &t, &u, &v,
                                      &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RFRIBBON) {
                const lrt_rfribbon4 *blocks = (const lrt_rfribbon4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_rfribbon4_isect(&blocks[blk0 + b], &rc, &t, &u, &v,
                                        &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RIBBON3) {
                const lrt_ribbon3_4 *blocks = (const lrt_ribbon3_4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_ribbon3_4_isect(&blocks[blk0 + b], &rc, &t, &u, &v,
                                        &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_QUAD ||
                s->prim_kind == TRI_PRIM_TETRA) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_quad4 *blk = (const lrt_quad4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    if (s->prim_kind == TRI_PRIM_QUAD)
                        tri_quad4_isect(blk, &rc, &t, &u, &v, &prim);
                    else
                        tri_tetra4_isect(blk, &rc, &t, &u, &v, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BILINEAR) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_quad4 *blk = (const lrt_quad4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_bilin4_isect(blk, &rc, &t, &u, &v, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_BEZPATCH) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_bezpatch4 *blk = (const lrt_bezpatch4 *)
                        tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_bezpatch4_isect(blk, &rc, &t, &u, &v, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_RBEZPATCH ||
                s->prim_kind == TRI_PRIM_TRIMNURBS) {
                const uint32_t *toff = NULL;
                const float *tpts = NULL;
                uint32_t tnl = 0;
                if (s->prim_kind == TRI_PRIM_TRIMNURBS) {
                    toff = s->trim_loop_off; tpts = s->trim_pts;
                    tnl = s->trim_nloops;
                }
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_rbezpatch4 *blk = (const lrt_rbezpatch4 *)
                        tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_rbezpatch4_isect(blk, &rc, &t, &u, &v, &prim, toff, tpts,
                                         tnl);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_SDF) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_sdf4 *blk = (const lrt_sdf4 *)tri_block_ptr(
                        s->blocks, blk0 + b, s->block_stride);
                    float t = t_max, u = 0.0f, v = 0.0f;
                    uint32_t prim = LRT_TRI_NO_HIT;
                    tri_sdf4_isect(blk, &rc, &t, &u, &v, &prim);
                    if (prim != LRT_TRI_NO_HIT) return 1;
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_SPHERE) {
                for (uint32_t b = 0; b < nblk; b++) {
                    const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                    const uint32_t *ids = (const uint32_t *)(f + 4 * width);
                    for (int lane = 0; lane < width; lane++) {
                        if (ids[lane] == LRT_TRI_NO_HIT) continue;
                        if (tri_sph_occluded_lane(f, width, lane, &rc, t_max))
                            return 1;
                    }
                }
                continue;
            }
            if (s->prim_kind == TRI_PRIM_USER) {
                const lrt_user4 *blocks = (const lrt_user4 *)s->blocks;
                for (uint32_t b = 0; b < nblk; b++) {
                    const lrt_user4 *blk = &blocks[blk0 + b];
                    for (int lane = 0; lane < 4; lane++) {
                        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
                        float tn;
                        if (!tri_slab_scalar(blk->lo_x, blk->lo_y, blk->lo_z,
                                             blk->hi_x, blk->hi_y, blk->hi_z,
                                             lane, &rc, t_max, &tn))
                            continue;
                        lrt_ray q = {{rc.org[0], rc.org[1], rc.org[2]},
                                     ray->tmin,
                                     {rc.dir[0], rc.dir[1], rc.dir[2]},
                                     t_max};
                        if (s->user_occ) {
                            if (s->user_occ(&q, blk->prim[lane], s->user_ptr))
                                return 1;
                        } else {
                            float t, u, v;
                            if (s->user_isect(&q, blk->prim[lane], s->user_ptr,
                                              &t, &u, &v) &&
                                t >= ray->tmin && t <= t_max)
                                return 1;
                        }
                    }
                }
                continue;
            }
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float t, u, v;
                    if (tri_isect_lane_s(s, f, width, lane, &rc, t_max, &t, &u, &v)) {
                        return 1;
                    }
                }
            }
            continue;
        }

        const float *lo_x, *lo_y, *lo_z, *hi_x, *hi_y, *hi_z;
        const uint32_t *child;
        int nchildren;
        float dec[48];
        if (width == 4) {
            const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
            lo_x = n->lo_x; lo_y = n->lo_y; lo_z = n->lo_z;
            hi_x = n->hi_x; hi_y = n->hi_y; hi_z = n->hi_z;
            child = n->child;
            nchildren = (int)n->nchildren;
        } else if (s->quantized) {
            const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(ref)];
            tri_bvh8q_decode(n, dec, dec + 8, dec + 16, dec + 24, dec + 32,
                             dec + 40);
            lo_x = dec; lo_y = dec + 8; lo_z = dec + 16;
            hi_x = dec + 24; hi_y = dec + 32; hi_z = dec + 40;
            child = n->child;
            nchildren = (int)n->nchildren;
        } else {
            const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(ref)];
            lo_x = n->lo_x; lo_y = n->lo_y; lo_z = n->lo_z;
            hi_x = n->hi_x; hi_y = n->hi_y; hi_z = n->hi_z;
            child = n->child;
            nchildren = (int)n->nchildren;
        }
        if (sp + nchildren > TRI_STACK_SIZE) return 0;
        for (int i = 0; i < nchildren; i++) {
            float tnear;
            if (tri_slab_scalar(lo_x, lo_y, lo_z, hi_x, hi_y, hi_z, i, &rc,
                                t_max, &tnear)) {
                stack[sp++] = child[i];
            }
        }
    }
    return 0;
}

/* ---- Quantized-triangle leaves: scalar decode + Moller-Trumbore --------- */

static inline uint32_t tri_qtri_prim(const lrt_tri_scene *s, const void *blk,
                                     int lane) {
    if (s->qfmt == LRT_QTRI_Q16) return ((const lrt_qtri16 *)blk)->prim_id[lane];
    if (s->qfmt == LRT_QTRI_FP4) return ((const lrt_qtri4 *)blk)->prim_id[lane];
    return ((const lrt_qtri8 *)blk)->prim_id[lane];
}

/* Moller-Trumbore on explicit v0,e1,e2 (same epsilon/semantics as
 * tri_isect_lane). */
static inline int tri_mt_scalar(const float v0[3], const float e1[3],
                                const float e2[3], const tri_ray_ctx *rc,
                                float t_best, float *t, float *u, float *v) {
    float px = rc->dir[1] * e2[2] - rc->dir[2] * e2[1];
    float py = rc->dir[2] * e2[0] - rc->dir[0] * e2[2];
    float pz = rc->dir[0] * e2[1] - rc->dir[1] * e2[0];
    float det = e1[0] * px + e1[1] * py + e1[2] * pz;
    if (tri_isect_det_parallel(e1[0], e1[1], e1[2], e2[0], e2[1], e2[2], det)) return 0;
    float inv = 1.0f / det;
    float tvx = rc->org[0] - v0[0], tvy = rc->org[1] - v0[1],
          tvz = rc->org[2] - v0[2];
    float uu = (tvx * px + tvy * py + tvz * pz) * inv;
    if (!(uu >= 0.0f && uu <= 1.0f)) return 0;
    float qx = tvy * e1[2] - tvz * e1[1];
    float qy = tvz * e1[0] - tvx * e1[2];
    float qz = tvx * e1[1] - tvy * e1[0];
    float vv = (rc->dir[0] * qx + rc->dir[1] * qy + rc->dir[2] * qz) * inv;
    if (!(vv >= 0.0f && uu + vv <= 1.0f)) return 0;
    float tt = (e2[0] * qx + e2[1] * qy + e2[2] * qz) * inv;
    if (!(tt >= rc->tmin && tt < t_best)) return 0;
    *t = tt;
    *u = uu;
    *v = vv;
    return 1;
}

static inline void tri_qtri_block_isect(const lrt_tri_scene *s, const void *blk,
                                        const tri_ray_ctx *rc, float *best_t,
                                        float *best_u, float *best_v,
                                        uint32_t *best_prim) {
    for (int lane = 0; lane < 4; lane++) {
        uint32_t prim = tri_qtri_prim(s, blk, lane);
        if (prim == LRT_TRI_NO_HIT) continue;
        float v0[3], v1[3], v2[3];
        tri_qtri_decode_lane(s, blk, lane, v0, v1, v2);
        float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
        float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        float t, u, v;
        if (tri_mt_scalar(v0, e1, e2, rc, *best_t, &t, &u, &v)) {
            *best_t = t;
            *best_u = u;
            *best_v = v;
            *best_prim = prim;
        }
    }
}

static inline int tri_qtri_block_occluded(const lrt_tri_scene *s,
                                          const void *blk, const tri_ray_ctx *rc,
                                          float t_max) {
    for (int lane = 0; lane < 4; lane++) {
        uint32_t prim = tri_qtri_prim(s, blk, lane);
        if (prim == LRT_TRI_NO_HIT) continue;
        float v0[3], v1[3], v2[3];
        tri_qtri_decode_lane(s, blk, lane, v0, v1, v2);
        float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
        float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        float t, u, v;
        if (tri_mt_scalar(v0, e1, e2, rc, t_max, &t, &u, &v)) return 1;
    }
    return 0;
}

#if !LRT_TRI_HAS_SSE4
/* Scalar BVH4 traversal over quantized leaves (non-SSE fallback). */
static int tri_qtri_intersect_scalar(const lrt_tri_scene *s, const lrt_ray *ray,
                                     lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            for (uint32_t b = 0; b < nblk; b++)
                tri_qtri_block_isect(
                    s, tri_block_ptr(s->blocks, blk0 + b, s->block_stride), &rc,
                    &best_t, &best_u, &best_v, &best_prim);
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        int nch = (int)n->nchildren;
        uint32_t hit_ref[4];
        float hit_tn[4];
        int nhit = 0;
        for (int i = 0; i < nch; i++) {
            float tnear;
            if (tri_slab_scalar(n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y,
                                n->hi_z, i, &rc, best_t, &tnear)) {
                int j = nhit++;
                while (j > 0 && hit_tn[j - 1] > tnear) {
                    hit_tn[j] = hit_tn[j - 1];
                    hit_ref[j] = hit_ref[j - 1];
                    j--;
                }
                hit_tn[j] = tnear;
                hit_ref[j] = n->child[i];
            }
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_qtri_occluded_scalar(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++)
                if (tri_qtri_block_occluded(
                        s, tri_block_ptr(s->blocks, blk0 + b, s->block_stride),
                        &rc, t_max))
                    return 1;
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        int nch = (int)n->nchildren;
        for (int i = 0; i < nch; i++) {
            float tnear;
            if (tri_slab_scalar(n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y,
                                n->hi_z, i, &rc, t_max, &tnear)) {
                if (sp < TRI_STACK_SIZE) stack[sp++] = n->child[i];
            }
        }
    }
    return 0;
}
#endif /* !LRT_TRI_HAS_SSE4 */

/* ------------------------------------------------------------------------- */
/* SSE4 kernels (BVH4).                                                      */
/* ------------------------------------------------------------------------- */
#if LRT_TRI_HAS_SSE4

typedef struct tri_sse_ctx {
    __m128 orgx, orgy, orgz;
    __m128 invdx, invdy, invdz;
    __m128 oinvx, oinvy, oinvz; /* org * invd (clamped), for FMA slab */
    __m128 dirx, diry, dirz;
    __m128 tmin;
} tri_sse_ctx;

static inline void tri_sse_setup(const tri_ray_ctx *rc, tri_sse_ctx *sc) {
    sc->orgx = _mm_set1_ps(rc->org[0]);
    sc->orgy = _mm_set1_ps(rc->org[1]);
    sc->orgz = _mm_set1_ps(rc->org[2]);
#ifdef LRT_TRI_SLAB_ROBUST
    sc->invdx = _mm_set1_ps(rc->sinv[0]);
    sc->invdy = _mm_set1_ps(rc->sinv[1]);
    sc->invdz = _mm_set1_ps(rc->sinv[2]);
#else
    sc->invdx = _mm_set1_ps(rc->invd[0]);
    sc->invdy = _mm_set1_ps(rc->invd[1]);
    sc->invdz = _mm_set1_ps(rc->invd[2]);
#endif
    sc->oinvx = _mm_set1_ps(rc->oinv[0]);
    sc->oinvy = _mm_set1_ps(rc->oinv[1]);
    sc->oinvz = _mm_set1_ps(rc->oinv[2]);
    sc->dirx = _mm_set1_ps(rc->dir[0]);
    sc->diry = _mm_set1_ps(rc->dir[1]);
    sc->dirz = _mm_set1_ps(rc->dir[2]);
    sc->tmin = _mm_set1_ps(rc->tmin);
}

/* One ray vs the 4 child boxes of a BVH4 node. Returns hit mask; writes the
 * per-slot entry distances to tnear_out (aligned 16). */
static inline int tri_bvh4_slab_sse(const lrt_bvh4_node *n,
                                    const tri_sse_ctx *sc, __m128 t_best,
                                    float *tnear_out) {
#if LRT_TRI_HAS_AVX2 && !defined(LRT_TRI_SLAB_ROBUST) /* FMA: plane = bound*invd - org*invd */
    __m128 tlx = _mm_fmsub_ps(_mm_load_ps(n->lo_x), sc->invdx, sc->oinvx);
    __m128 thx = _mm_fmsub_ps(_mm_load_ps(n->hi_x), sc->invdx, sc->oinvx);
    __m128 tly = _mm_fmsub_ps(_mm_load_ps(n->lo_y), sc->invdy, sc->oinvy);
    __m128 thy = _mm_fmsub_ps(_mm_load_ps(n->hi_y), sc->invdy, sc->oinvy);
    __m128 tlz = _mm_fmsub_ps(_mm_load_ps(n->lo_z), sc->invdz, sc->oinvz);
    __m128 thz = _mm_fmsub_ps(_mm_load_ps(n->hi_z), sc->invdz, sc->oinvz);
#else
    __m128 tlx = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->lo_x), sc->orgx), sc->invdx);
    __m128 thx = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->hi_x), sc->orgx), sc->invdx);
    __m128 tly = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->lo_y), sc->orgy), sc->invdy);
    __m128 thy = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->hi_y), sc->orgy), sc->invdy);
    __m128 tlz = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->lo_z), sc->orgz), sc->invdz);
    __m128 thz = _mm_mul_ps(_mm_sub_ps(_mm_load_ps(n->hi_z), sc->orgz), sc->invdz);
#endif
    __m128 tnear = _mm_max_ps(
        _mm_max_ps(TRI_SLAB_TN_PS(tlx, thx), TRI_SLAB_TN_PS(tly, thy)),
        _mm_max_ps(TRI_SLAB_TN_PS(tlz, thz), sc->tmin));
    __m128 tfar = _mm_min_ps(
        _mm_min_ps(_mm_max_ps(tlx, thx), _mm_max_ps(tly, thy)),
        _mm_min_ps(_mm_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm_mul_ps(tfar, _mm_set1_ps(TRI_SLAB_K));
#endif
    _mm_store_ps(tnear_out, tnear);
    return _mm_movemask_ps(_mm_cmple_ps(tnear, tfar));
}

/* 4-wide SoA Moller-Trumbore over one block. Updates best hit in place. */
#if defined(LRT_TRI_WATERTIGHT_TRI)
#define TWLT(a, b) _mm_cmplt_ps(a, b)
#define TWGT(a, b) _mm_cmpgt_ps(a, b)
#define TWGE(a, b) _mm_cmpge_ps(a, b)
#define TWNEQ(a, b) _mm_cmpneq_ps(a, b)
/* SIMD watertight leaf (4 lanes): tri_woop_one's operations in its order (no
 * FMA, same association), so every lane is bit-identical to the scalar test
 * and the formal results (tri_woop_one_refines, woop_no_gap_bits) carry over.
 * Comparisons keep the scalar NaN behaviour: ordered <, >, >=, and an
 * unordered != for `det == 0 -> reject`. The closest lane is the minimum t,
 * lowest lane on ties, which is what the scalar lane loop with a strict
 * `t < best` update returns. */
typedef struct tri_woop4_ctx {
    __m128 sx, sy, sz, ox, oy, oz, tmin;
    int kx, ky, kz;
} tri_woop4_ctx;
static inline void tri_woop4_setup(const tri_ray_ctx *rc, tri_woop4_ctx *w) {
    const float *d = rc->dir, *o = rc->org;
    float a0 = copysignf(d[0], 1.0f), a1 = copysignf(d[1], 1.0f), a2 = copysignf(d[2], 1.0f);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    int kx = kz + 1;
    if (kx == 3) kx = 0;
    int ky = kx + 1;
    if (ky == 3) ky = 0;
    if (d[kz] < 0.0f) {
        int t = kx;
        kx = ky;
        ky = t;
    }
    w->kx = kx;
    w->ky = ky;
    w->kz = kz;
    w->sx = _mm_set1_ps(d[kx] / d[kz]);
    w->sy = _mm_set1_ps(d[ky] / d[kz]);
    w->sz = _mm_set1_ps(1.0f / d[kz]);
    w->ox = _mm_set1_ps(o[kx]);
    w->oy = _mm_set1_ps(o[ky]);
    w->oz = _mm_set1_ps(o[kz]);
    w->tmin = _mm_set1_ps(rc->tmin);
}
/* Lane mask of accepted hits in [tmin, best). */
static inline int tri_woop4_lanes(const float *wb, const uint32_t *ids,
                                  const tri_woop4_ctx *w, float best, __m128 *tt_o,
                                  __m128 *ve_o, __m128 *we_o, __m128 *det_o) {
    const int kx = w->kx, ky = w->ky, kz = w->kz;
    __m128 ax = _mm_sub_ps(_mm_loadu_ps(wb + (0 + kx) * 4), w->ox), ay = _mm_sub_ps(_mm_loadu_ps(wb + (0 + ky) * 4), w->oy),
       az = _mm_sub_ps(_mm_loadu_ps(wb + (0 + kz) * 4), w->oz);
    __m128 bx = _mm_sub_ps(_mm_loadu_ps(wb + (3 + kx) * 4), w->ox), by = _mm_sub_ps(_mm_loadu_ps(wb + (3 + ky) * 4), w->oy),
       bz = _mm_sub_ps(_mm_loadu_ps(wb + (3 + kz) * 4), w->oz);
    __m128 cx = _mm_sub_ps(_mm_loadu_ps(wb + (6 + kx) * 4), w->ox), cy = _mm_sub_ps(_mm_loadu_ps(wb + (6 + ky) * 4), w->oy),
       cz = _mm_sub_ps(_mm_loadu_ps(wb + (6 + kz) * 4), w->oz);
    ax = _mm_sub_ps(ax, _mm_mul_ps(w->sx, az));
    ay = _mm_sub_ps(ay, _mm_mul_ps(w->sy, az));
    bx = _mm_sub_ps(bx, _mm_mul_ps(w->sx, bz));
    by = _mm_sub_ps(by, _mm_mul_ps(w->sy, bz));
    cx = _mm_sub_ps(cx, _mm_mul_ps(w->sx, cz));
    cy = _mm_sub_ps(cy, _mm_mul_ps(w->sy, cz));
    __m128 ue = _mm_sub_ps(_mm_mul_ps(cx, by), _mm_mul_ps(cy, bx));
    __m128 ve = _mm_sub_ps(_mm_mul_ps(ax, cy), _mm_mul_ps(ay, cx));
    __m128 we = _mm_sub_ps(_mm_mul_ps(bx, ay), _mm_mul_ps(by, ax));
    __m128 z = _mm_setzero_ps();
    __m128 neg = _mm_or_ps(_mm_or_ps(TWLT(ue, z), TWLT(ve, z)), TWLT(we, z));
    __m128 pos = _mm_or_ps(_mm_or_ps(TWGT(ue, z), TWGT(ve, z)), TWGT(we, z));
    __m128 det = _mm_add_ps(_mm_add_ps(ue, ve), we);
    {
        /* no lane passes the edge-sign / det test: skip the divide (same
         * result, the t range test below can only reject further) */
        int em = _mm_movemask_ps(_mm_andnot_ps(_mm_and_ps(neg, pos), _mm_cmpneq_ps(det, z)));
        if (!em) {
            *tt_o = *ve_o = *we_o = *det_o = z;
            return 0;
        }
    }
    __m128 num = _mm_add_ps(_mm_add_ps(_mm_mul_ps(ue, _mm_mul_ps(w->sz, az)), _mm_mul_ps(ve, _mm_mul_ps(w->sz, bz))), _mm_mul_ps(we, _mm_mul_ps(w->sz, cz)));
    __m128 tt = _mm_div_ps(num, det);
    __m128 ok = _mm_andnot_ps(_mm_and_ps(neg, pos), TWNEQ(det, z));
    ok = _mm_and_ps(ok, _mm_and_ps(TWGE(tt, w->tmin), TWLT(tt, _mm_set1_ps(best))));
    int m = _mm_movemask_ps(ok);
    for (int l = 0; l < 4; l++)
        if (ids[l] == LRT_TRI_NO_HIT) m &= ~(1 << l);
    *tt_o = tt;
    *ve_o = ve;
    *we_o = we;
    *det_o = det;
    return m;
}
static inline void tri_woop4_block(const float *wb, const uint32_t *ids,
                                   const tri_woop4_ctx *w, float *best_t,
                                   float *best_u, float *best_v, uint32_t *best_prim) {
    __m128 tt, ve, we, det;
    int m = tri_woop4_lanes(wb, ids, w, *best_t, &tt, &ve, &we, &det);
    if (!m) return;
    _Alignas(32) float T[4], V[4], WW[4], D[4];
    _mm_store_ps(T, tt);
    _mm_store_ps(V, ve);
    _mm_store_ps(WW, we);
    _mm_store_ps(D, det);
    int bl = -1;
    float bt = *best_t;
    for (int l = 0; l < 4; l++)
        if (((m >> l) & 1) && T[l] < bt) {
            bt = T[l];
            bl = l;
        }
    *best_t = bt;
    *best_u = V[bl] / D[bl];
    *best_v = WW[bl] / D[bl];
    *best_prim = ids[bl];
}
static inline int tri_woop4_block_occ(const float *wb, const uint32_t *ids,
                                      const tri_woop4_ctx *w, float tmax) {
    __m128 tt, ve, we, det;
    return tri_woop4_lanes(wb, ids, w, tmax, &tt, &ve, &we, &det) != 0;
}
#undef TWLT
#undef TWGT
#undef TWGE
#undef TWNEQ
#endif

static inline void tri_block_isect_sse(const lrt_tri4 *blk,
                                       const tri_sse_ctx *sc, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    __m128 e1x = _mm_load_ps(blk->e1x), e1y = _mm_load_ps(blk->e1y),
           e1z = _mm_load_ps(blk->e1z);
    __m128 e2x = _mm_load_ps(blk->e2x), e2y = _mm_load_ps(blk->e2y),
           e2z = _mm_load_ps(blk->e2z);

    /* pvec = dir x e2 */
    __m128 px = _mm_sub_ps(_mm_mul_ps(sc->diry, e2z), _mm_mul_ps(sc->dirz, e2y));
    __m128 py = _mm_sub_ps(_mm_mul_ps(sc->dirz, e2x), _mm_mul_ps(sc->dirx, e2z));
    __m128 pz = _mm_sub_ps(_mm_mul_ps(sc->dirx, e2y), _mm_mul_ps(sc->diry, e2x));

    __m128 det = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e1x, px), _mm_mul_ps(e1y, py)),
                            _mm_mul_ps(e1z, pz));
    __m128 valid = tri_isect_det_parallel4(e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!_mm_movemask_ps(valid)) return;

    __m128 inv_det = _mm_div_ps(_mm_set1_ps(1.0f), det);

    __m128 tvx = _mm_sub_ps(sc->orgx, _mm_load_ps(blk->v0x));
    __m128 tvy = _mm_sub_ps(sc->orgy, _mm_load_ps(blk->v0y));
    __m128 tvz = _mm_sub_ps(sc->orgz, _mm_load_ps(blk->v0z));

    __m128 u = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(tvx, px), _mm_mul_ps(tvy, py)),
                   _mm_mul_ps(tvz, pz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(u, _mm_setzero_ps()));
    valid = _mm_and_ps(valid, _mm_cmple_ps(u, _mm_set1_ps(1.0f)));
    if (!_mm_movemask_ps(valid)) return;

    /* qvec = tvec x e1 */
    __m128 qx = _mm_sub_ps(_mm_mul_ps(tvy, e1z), _mm_mul_ps(tvz, e1y));
    __m128 qy = _mm_sub_ps(_mm_mul_ps(tvz, e1x), _mm_mul_ps(tvx, e1z));
    __m128 qz = _mm_sub_ps(_mm_mul_ps(tvx, e1y), _mm_mul_ps(tvy, e1x));

    __m128 v = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(sc->dirx, qx), _mm_mul_ps(sc->diry, qy)),
                   _mm_mul_ps(sc->dirz, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(v, _mm_setzero_ps()));
    valid = _mm_and_ps(valid, _mm_cmple_ps(_mm_add_ps(u, v), _mm_set1_ps(1.0f)));
    if (!_mm_movemask_ps(valid)) return;

    __m128 t = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(e2x, qx), _mm_mul_ps(e2y, qy)),
                   _mm_mul_ps(e2z, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(t, sc->tmin));
    valid = _mm_and_ps(valid, _mm_cmplt_ps(t, _mm_set1_ps(*best_t)));
    int mask = _mm_movemask_ps(valid);
    if (!mask) return;

    float ta[4], ua[4], va[4];
    _mm_storeu_ps(ta, t);
    _mm_storeu_ps(ua, u);
    _mm_storeu_ps(va, v);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_v = va[lane];
            *best_prim = blk->prim_id[lane];
        }
    }
}

/* 4-wide Moller-Trumbore on decoded SoA vertices (for quantized leaves).
 * prim[] supplies the per-lane primitive ids. */
static inline __m128 tri_fma4(__m128 a, __m128 b, __m128 c) {
#if LRT_TRI_HAS_AVX2
    return _mm_fmadd_ps(a, b, c);
#else
    return _mm_add_ps(_mm_mul_ps(a, b), c);
#endif
}
static inline __m128 tri_load4_u8(const uint8_t *p) {
    int v;
    memcpy(&v, p, 4);
    return _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(v)));
}
static inline __m128 tri_load4_u16(const uint16_t *p) {
    return _mm_cvtepi32_ps(
        _mm_cvtepu16_epi32(_mm_loadl_epi64((const __m128i *)(const void *)p)));
}

static inline void tri_mt4_decoded_sse(__m128 v0x, __m128 v0y, __m128 v0z,
                                       __m128 v1x, __m128 v1y, __m128 v1z,
                                       __m128 v2x, __m128 v2y, __m128 v2z,
                                       const tri_sse_ctx *sc,
                                       const uint32_t *prim, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    __m128 e1x = _mm_sub_ps(v1x, v0x), e1y = _mm_sub_ps(v1y, v0y),
           e1z = _mm_sub_ps(v1z, v0z);
    __m128 e2x = _mm_sub_ps(v2x, v0x), e2y = _mm_sub_ps(v2y, v0y),
           e2z = _mm_sub_ps(v2z, v0z);
    __m128 px = _mm_sub_ps(_mm_mul_ps(sc->diry, e2z), _mm_mul_ps(sc->dirz, e2y));
    __m128 py = _mm_sub_ps(_mm_mul_ps(sc->dirz, e2x), _mm_mul_ps(sc->dirx, e2z));
    __m128 pz = _mm_sub_ps(_mm_mul_ps(sc->dirx, e2y), _mm_mul_ps(sc->diry, e2x));
    __m128 det = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e1x, px), _mm_mul_ps(e1y, py)),
                            _mm_mul_ps(e1z, pz));
    __m128 valid = tri_isect_det_parallel4(e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!_mm_movemask_ps(valid)) return;
    __m128 inv_det = _mm_div_ps(_mm_set1_ps(1.0f), det);
    __m128 tvx = _mm_sub_ps(sc->orgx, v0x);
    __m128 tvy = _mm_sub_ps(sc->orgy, v0y);
    __m128 tvz = _mm_sub_ps(sc->orgz, v0z);
    __m128 u = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(tvx, px), _mm_mul_ps(tvy, py)),
                   _mm_mul_ps(tvz, pz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(u, _mm_setzero_ps()),
                                         _mm_cmple_ps(u, _mm_set1_ps(1.0f))));
    if (!_mm_movemask_ps(valid)) return;
    __m128 qx = _mm_sub_ps(_mm_mul_ps(tvy, e1z), _mm_mul_ps(tvz, e1y));
    __m128 qy = _mm_sub_ps(_mm_mul_ps(tvz, e1x), _mm_mul_ps(tvx, e1z));
    __m128 qz = _mm_sub_ps(_mm_mul_ps(tvx, e1y), _mm_mul_ps(tvy, e1x));
    __m128 v = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(sc->dirx, qx), _mm_mul_ps(sc->diry, qy)),
                   _mm_mul_ps(sc->dirz, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(v, _mm_setzero_ps()),
                                         _mm_cmple_ps(_mm_add_ps(u, v),
                                                      _mm_set1_ps(1.0f))));
    if (!_mm_movemask_ps(valid)) return;
    __m128 t = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(e2x, qx), _mm_mul_ps(e2y, qy)),
                   _mm_mul_ps(e2z, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(t, sc->tmin));
    valid = _mm_and_ps(valid, _mm_cmplt_ps(t, _mm_set1_ps(*best_t)));
    int mask = _mm_movemask_ps(valid);
    if (!mask) return;
    float ta[4], ua[4], va[4];
    _mm_storeu_ps(ta, t);
    _mm_storeu_ps(ua, u);
    _mm_storeu_ps(va, v);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_v = va[lane];
            *best_prim = prim[lane];
        }
    }
}

/* q16/q8 SIMD decode (cvt + fma) then 4-wide MT. */
static inline void tri_qtri16_isect_sse(const lrt_qtri16 *b,
                                        const tri_sse_ctx *sc, const __m128 og[3],
                                        const __m128 sg[3], float *bt, float *bu,
                                        float *bv, uint32_t *bp) {
    __m128 v0x = tri_fma4(tri_load4_u16(b->qv0x), sg[0], og[0]);
    __m128 v0y = tri_fma4(tri_load4_u16(b->qv0y), sg[1], og[1]);
    __m128 v0z = tri_fma4(tri_load4_u16(b->qv0z), sg[2], og[2]);
    __m128 v1x = tri_fma4(tri_load4_u16(b->qv1x), sg[0], og[0]);
    __m128 v1y = tri_fma4(tri_load4_u16(b->qv1y), sg[1], og[1]);
    __m128 v1z = tri_fma4(tri_load4_u16(b->qv1z), sg[2], og[2]);
    __m128 v2x = tri_fma4(tri_load4_u16(b->qv2x), sg[0], og[0]);
    __m128 v2y = tri_fma4(tri_load4_u16(b->qv2y), sg[1], og[1]);
    __m128 v2z = tri_fma4(tri_load4_u16(b->qv2z), sg[2], og[2]);
    tri_mt4_decoded_sse(v0x, v0y, v0z, v1x, v1y, v1z, v2x, v2y, v2z, sc,
                        b->prim_id, bt, bu, bv, bp);
}
static inline void tri_qtri8_isect_sse(const lrt_qtri8 *b, const tri_sse_ctx *sc,
                                       float *bt, float *bu, float *bv,
                                       uint32_t *bp) {
    __m128 ox = _mm_set1_ps(b->org[0]), oy = _mm_set1_ps(b->org[1]),
           oz = _mm_set1_ps(b->org[2]);
    __m128 sx = _mm_set1_ps(b->scale[0]), sy = _mm_set1_ps(b->scale[1]),
           sz = _mm_set1_ps(b->scale[2]);
    __m128 v0x = tri_fma4(tri_load4_u8(b->qv0x), sx, ox);
    __m128 v0y = tri_fma4(tri_load4_u8(b->qv0y), sy, oy);
    __m128 v0z = tri_fma4(tri_load4_u8(b->qv0z), sz, oz);
    __m128 v1x = tri_fma4(tri_load4_u8(b->qv1x), sx, ox);
    __m128 v1y = tri_fma4(tri_load4_u8(b->qv1y), sy, oy);
    __m128 v1z = tri_fma4(tri_load4_u8(b->qv1z), sz, oz);
    __m128 v2x = tri_fma4(tri_load4_u8(b->qv2x), sx, ox);
    __m128 v2y = tri_fma4(tri_load4_u8(b->qv2y), sy, oy);
    __m128 v2z = tri_fma4(tri_load4_u8(b->qv2z), sz, oz);
    tri_mt4_decoded_sse(v0x, v0y, v0z, v1x, v1y, v1z, v2x, v2y, v2z, sc,
                        b->prim_id, bt, bu, bv, bp);
}

/* Any-hit variant: returns 1 if any lane hits within (tmin, tmax]. */
static inline int tri_block_occluded_sse(const lrt_tri4 *blk,
                                         const tri_sse_ctx *sc, __m128 tmax) {
    __m128 e1x = _mm_load_ps(blk->e1x), e1y = _mm_load_ps(blk->e1y),
           e1z = _mm_load_ps(blk->e1z);
    __m128 e2x = _mm_load_ps(blk->e2x), e2y = _mm_load_ps(blk->e2y),
           e2z = _mm_load_ps(blk->e2z);
    __m128 px = _mm_sub_ps(_mm_mul_ps(sc->diry, e2z), _mm_mul_ps(sc->dirz, e2y));
    __m128 py = _mm_sub_ps(_mm_mul_ps(sc->dirz, e2x), _mm_mul_ps(sc->dirx, e2z));
    __m128 pz = _mm_sub_ps(_mm_mul_ps(sc->dirx, e2y), _mm_mul_ps(sc->diry, e2x));
    __m128 det = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e1x, px), _mm_mul_ps(e1y, py)),
                            _mm_mul_ps(e1z, pz));
    __m128 valid = tri_isect_det_parallel4(e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!_mm_movemask_ps(valid)) return 0;
    __m128 inv_det = _mm_div_ps(_mm_set1_ps(1.0f), det);
    __m128 tvx = _mm_sub_ps(sc->orgx, _mm_load_ps(blk->v0x));
    __m128 tvy = _mm_sub_ps(sc->orgy, _mm_load_ps(blk->v0y));
    __m128 tvz = _mm_sub_ps(sc->orgz, _mm_load_ps(blk->v0z));
    __m128 u = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(tvx, px), _mm_mul_ps(tvy, py)),
                   _mm_mul_ps(tvz, pz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(u, _mm_setzero_ps()));
    valid = _mm_and_ps(valid, _mm_cmple_ps(u, _mm_set1_ps(1.0f)));
    if (!_mm_movemask_ps(valid)) return 0;
    __m128 qx = _mm_sub_ps(_mm_mul_ps(tvy, e1z), _mm_mul_ps(tvz, e1y));
    __m128 qy = _mm_sub_ps(_mm_mul_ps(tvz, e1x), _mm_mul_ps(tvx, e1z));
    __m128 qz = _mm_sub_ps(_mm_mul_ps(tvx, e1y), _mm_mul_ps(tvy, e1x));
    __m128 v = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(sc->dirx, qx), _mm_mul_ps(sc->diry, qy)),
                   _mm_mul_ps(sc->dirz, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(v, _mm_setzero_ps()));
    valid = _mm_and_ps(valid, _mm_cmple_ps(_mm_add_ps(u, v), _mm_set1_ps(1.0f)));
    if (!_mm_movemask_ps(valid)) return 0;
    __m128 t = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(e2x, qx), _mm_mul_ps(e2y, qy)),
                   _mm_mul_ps(e2z, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_cmpge_ps(t, sc->tmin));
    /* half-open [tmin, tmax), like the scalar leaf (tri_isect_lane: tt >= t_best
     * rejects) and every closest-hit / GPU path; this was <= (closed), so SIMD
     * any-hit counted a blocker exactly at tmax (found by bvhcheck). */
    valid = _mm_and_ps(valid, _mm_cmplt_ps(t, tmax));
    return _mm_movemask_ps(valid) != 0;
}

static int tri_intersect_bvh4_sse(const lrt_tri_scene *s, const lrt_ray *ray,
                                  lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_EXACT_NEAREST
    tri_exn_ctx xc;
    tri_exn_setup(s, &rc, &xc);
#endif
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
#if defined(LRT_TRI_WATERTIGHT_TRI)
    tri_woop4_ctx wc;
    int wc_ready = 0; /* lazy: rays that reach no leaf skip the setup */
#endif

    float best_t = ray->tmax;
    float best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri4 *blocks = (const lrt_tri4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#if defined(LRT_TRI_WATERTIGHT_TRI)
                if (s->wblk) {
                    if (!wc_ready) {
                        tri_woop4_setup(&rc, &wc);
                        wc_ready = 1;
                    }
                    tri_woop4_block(s->wblk + (size_t)(blk0 + b) * 40, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 40 + 36),
                                    &wc, &best_t, &best_u, &best_v, &best_prim);
                    continue;
                }
#endif
                tri_block_isect_sse(&blocks[blk0 + b], &sc, &best_t, &best_u,
                                    &best_v, &best_prim);
            }
            continue;
        }

        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(TRI_CULL_T(best_t, ray->tmax)), tnear);
#ifdef LRT_TRI_EXACT_NEAREST
        for (int k = 0; k < 4; k++)
            tnear[k] = TRI_EXN_KEY(&xc, n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y, n->hi_z, k, rc.tmin);
#else
        for (int k = 0; k < 4; k++) tnear[k] = TRI_PUSH_TN(tnear[k], rc.tmin);
#endif
        mask &= (1 << n->nchildren) - 1;
#ifdef LRT_TRI_BITEXACT
        /* tri_intersect_scalar's order: insertion-sort hits by tnear (stable,
         * shift only while prev > tnear), push far-to-near. With the scalar
         * leaf/slab arithmetic this makes the SSE traversal visit, cull and
         * tie-break exactly like the scalar oracle. */
        {
            uint32_t hit_ref[4];
            float hit_tn[4];
            int nhit = 0;
            for (int slot = 0; slot < (int)n->nchildren; slot++) {
                if (!(mask & (1 << slot))) continue;
                int j = nhit++;
                while (j > 0 && hit_tn[j - 1] > tnear[slot]) {
                    hit_tn[j] = hit_tn[j - 1];
                    hit_ref[j] = hit_ref[j - 1];
                    j--;
                }
                hit_tn[j] = tnear[slot];
                hit_ref[j] = n->child[slot];
            }
            for (int j = nhit - 1; j >= 0; j--) {
                stack[sp].ref = hit_ref[j];
                stack[sp].tnear = hit_tn[j];
                sp++;
            }
        }
#else
        /* Push far-to-near following the precomputed octant order (no
         * per-node sort; the nearest child ends on top of the stack). */
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
#endif
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_bvh4_sse(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
#if defined(LRT_TRI_WATERTIGHT_TRI)
    tri_woop4_ctx wc;
    int wc_ready = 0; /* lazy: rays that reach no leaf skip the setup */
#endif

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri4 *blocks = (const lrt_tri4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#if defined(LRT_TRI_WATERTIGHT_TRI)
                if (s->wblk) {
                    if (!wc_ready) {
                        tri_woop4_setup(&rc, &wc);
                        wc_ready = 1;
                    }
                    if (tri_woop4_block_occ(s->wblk + (size_t)(blk0 + b) * 40,
                                            (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 40 + 36),
                                            &wc, ray->tmax))
                        return 1;
                    continue;
                }
#endif
                if (tri_block_occluded_sse(&blocks[blk0 + b], &sc, tmax4)) {
                    return 1;
                }
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        /* Unordered pushes: measured faster for any-hit than tnear-sorted,
         * octant-ordered, and eager-leaf variants on this workload. */
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Curve (capsule) traversal: SSE node tests, scalar capsule leaves ---- */
static int tri_curve_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                    lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);

    float best_t = ray->tmax;
    float best_u = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_crv4 *blocks = (const lrt_crv4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                tri_crv4_isect(&blocks[blk0 + b], &rc, &best_t, &best_u,
                               &best_prim);
            }
            continue;
        }

        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = 0.0f;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_curve_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_crv4 *blocks = (const lrt_crv4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                tri_crv4_isect(&blocks[blk0 + b], &rc, &t, &u, &prim);
                if (prim != LRT_TRI_NO_HIT) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Round-linear curve leaf: 4-wide SSE (the lrt_rlc4 block is SoA-4) ----- *
 * Lane-parallel port of tri_rlc_isect_one. Plain mul+add (no FMA) to track the
 * scalar reference's rounding. */
static inline __m128 rlc_dot4(__m128 ax, __m128 ay, __m128 az, __m128 bx,
                              __m128 by, __m128 bz) {
    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(ax, bx), _mm_mul_ps(ay, by)),
                      _mm_mul_ps(az, bz));
}
static inline __m128 rlc_madd4(__m128 a, __m128 b, __m128 c) { /* a*b + c */
    return _mm_add_ps(_mm_mul_ps(a, b), c);
}

/* ConeGeometry::isInsideCappedCone, 4-wide (all-ones lanes = inside). */
static inline __m128 rlc_inside_capped_cone4(__m128 cp0x, __m128 cp0y,
                                             __m128 cp0z, __m128 cr0,
                                             __m128 cp1x, __m128 cp1y,
                                             __m128 cp1z, __m128 cr1, __m128 px,
                                             __m128 py, __m128 pz) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    const __m128 Z = _mm_setzero_ps();
    __m128 ok = _mm_and_ps(_mm_cmplt_ps(cp1x, INF), _mm_cmplt_ps(cp0x, INF));
    __m128 dPx = _mm_sub_ps(cp1x, cp0x), dPy = _mm_sub_ps(cp1y, cp0y),
           dPz = _mm_sub_ps(cp1z, cp0z);
    __m128 dPdP = rlc_dot4(dPx, dPy, dPz, dPx, dPy, dPz);
    __m128 dr = _mm_sub_ps(cr1, cr0);
    __m128 r0dr = _mm_mul_ps(cr0, dr);
    __m128 g = _mm_sub_ps(dPdP, _mm_mul_ps(dr, dr));
    __m128 p0px = _mm_sub_ps(px, cp0x), p0py = _mm_sub_ps(py, cp0y),
           p0pz = _mm_sub_ps(pz, cp0z);
    __m128 y = rlc_dot4(p0px, p0py, p0pz, dPx, dPy, dPz);
    __m128 cap0 = _mm_add_ps(_mm_sub_ps(Z, r0dr), _mm_set1_ps(TRI_RLC_ULP));
    __m128 cap1 = _mm_add_ps(_mm_mul_ps(_mm_sub_ps(Z, cr1), dr), dPdP);
    ok = _mm_and_ps(ok, _mm_cmpgt_ps(y, cap0));
    ok = _mm_and_ps(ok, _mm_cmplt_ps(y, cap1));
    __m128 p0p2 = rlc_dot4(p0px, p0py, p0pz, p0px, p0py, p0pz);
    __m128 lhs = _mm_sub_ps(_mm_mul_ps(p0p2, g), _mm_mul_ps(y, y));
    __m128 rhs = _mm_add_ps(_mm_mul_ps(dPdP, _mm_mul_ps(cr0, cr0)),
                            _mm_mul_ps(_mm_set1_ps(2.0f), _mm_mul_ps(r0dr, y)));
    return _mm_and_ps(ok, _mm_cmplt_ps(lhs, rhs));
}

/* ConeGeometry::isClippedByPlane, 4-wide. */
static inline __m128 rlc_clipped_by_plane4(__m128 cp0x, __m128 cp0y,
                                           __m128 cp0z, __m128 cr0, __m128 cp1x,
                                           __m128 cp1y, __m128 cp1z, __m128 cr1,
                                           __m128 px, __m128 py, __m128 pz) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    __m128 ok = _mm_and_ps(_mm_cmplt_ps(cp1x, INF), _mm_cmplt_ps(cp0x, INF));
    __m128 dPx = _mm_sub_ps(cp1x, cp0x), dPy = _mm_sub_ps(cp1y, cp0y),
           dPz = _mm_sub_ps(cp1z, cp0z);
    __m128 r0dr = _mm_mul_ps(cr0, _mm_sub_ps(cr1, cr0));
    __m128 p0px = _mm_sub_ps(px, cp0x), p0py = _mm_sub_ps(py, cp0y),
           p0pz = _mm_sub_ps(pz, cp0z);
    __m128 y = rlc_dot4(p0px, p0py, p0pz, dPx, dPy, dPz);
    return _mm_and_ps(ok, _mm_cmpgt_ps(y, _mm_sub_ps(_mm_setzero_ps(), r0dr)));
}

static inline void tri_rlc4_isect_sse(const lrt_rlc4 *blk,
                                      const tri_sse_ctx *sc, float *best_t,
                                      float *best_u, uint32_t *best_prim) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    const __m128 NINF = _mm_set1_ps(-TRI_INF_F);
    const __m128 Z = _mm_setzero_ps();
    const __m128 ONE = _mm_set1_ps(1.0f);
    const __m128 ulpneg = _mm_set1_ps(-TRI_RLC_ULP);

    __m128 dirx = sc->dirx, diry = sc->diry, dirz = sc->dirz;
    __m128 orgx = sc->orgx, orgy = sc->orgy, orgz = sc->orgz;
    __m128 dOdO = rlc_dot4(dirx, diry, dirz, dirx, diry, dirz);
    __m128 rcp_dOdO = _mm_div_ps(ONE, dOdO);

    __m128 p0x = _mm_loadu_ps(blk->p0x), p0y = _mm_loadu_ps(blk->p0y),
           p0z = _mm_loadu_ps(blk->p0z), r0 = _mm_loadu_ps(blk->r0);
    __m128 p1x = _mm_loadu_ps(blk->p1x), p1y = _mm_loadu_ps(blk->p1y),
           p1z = _mm_loadu_ps(blk->p1z), r1 = _mm_loadu_ps(blk->r1);
    __m128 pLx = _mm_loadu_ps(blk->pLx), pLy = _mm_loadu_ps(blk->pLy),
           pLz = _mm_loadu_ps(blk->pLz), rL = _mm_loadu_ps(blk->rL);
    __m128 pRx = _mm_loadu_ps(blk->pRx), pRy = _mm_loadu_ps(blk->pRy),
           pRz = _mm_loadu_ps(blk->pRz), rR = _mm_loadu_ps(blk->rR);

    /* re-center ray origin near each segment */
    __m128 cx = _mm_mul_ps(_mm_set1_ps(0.5f), _mm_add_ps(p0x, p1x));
    __m128 cy = _mm_mul_ps(_mm_set1_ps(0.5f), _mm_add_ps(p0y, p1y));
    __m128 cz = _mm_mul_ps(_mm_set1_ps(0.5f), _mm_add_ps(p0z, p1z));
    __m128 dt = _mm_mul_ps(rlc_dot4(_mm_sub_ps(cx, orgx), _mm_sub_ps(cy, orgy),
                                    _mm_sub_ps(cz, orgz), dirx, diry, dirz),
                           rcp_dOdO);
    __m128 ox = rlc_madd4(dt, dirx, orgx);
    __m128 oy = rlc_madd4(dt, diry, orgy);
    __m128 oz = rlc_madd4(dt, dirz, orgz);

    __m128 dPx = _mm_sub_ps(p1x, p0x), dPy = _mm_sub_ps(p1y, p0y),
           dPz = _mm_sub_ps(p1z, p0z);
    __m128 dPdP = rlc_dot4(dPx, dPy, dPz, dPx, dPy, dPz);
    __m128 dr = _mm_sub_ps(r1, r0);
    __m128 r0dr = _mm_mul_ps(r0, dr);
    __m128 g = _mm_sub_ps(dPdP, _mm_mul_ps(dr, dr));
    __m128 Ox = _mm_sub_ps(ox, p0x), Oy = _mm_sub_ps(oy, p0y),
           Oz = _mm_sub_ps(oz, p0z);
    __m128 OdP = rlc_dot4(Ox, Oy, Oz, dPx, dPy, dPz);
    __m128 dOdP = rlc_dot4(dirx, diry, dirz, dPx, dPy, dPz);
    __m128 yp = _mm_add_ps(OdP, r0dr);

    /* cone quadratic */
    __m128 OO = rlc_dot4(Ox, Oy, Oz, Ox, Oy, Oz);
    __m128 OdO = rlc_dot4(dirx, diry, dirz, Ox, Oy, Oz);
    __m128 A = _mm_sub_ps(_mm_mul_ps(g, dOdO), _mm_mul_ps(dOdP, dOdP));
    __m128 B = _mm_mul_ps(_mm_set1_ps(2.0f),
                          _mm_sub_ps(_mm_mul_ps(g, OdO), _mm_mul_ps(dOdP, yp)));
    __m128 C = _mm_sub_ps(
        _mm_sub_ps(_mm_sub_ps(_mm_mul_ps(g, OO), _mm_mul_ps(OdP, OdP)),
                   _mm_mul_ps(_mm_mul_ps(r0, r0), dPdP)),
        _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(2.0f), r0dr), OdP));
    __m128 D = _mm_sub_ps(_mm_mul_ps(B, B),
                          _mm_mul_ps(_mm_set1_ps(4.0f), _mm_mul_ps(A, C)));
    const __m128 absmask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    __m128 cone_ok = _mm_and_ps(
        _mm_and_ps(_mm_cmpge_ps(D, Z), _mm_cmpgt_ps(g, Z)),
        _mm_cmpgt_ps(_mm_and_ps(A, absmask), _mm_set1_ps(TRI_RLC_MIN_A)));
    __m128 Q = _mm_sqrt_ps(_mm_max_ps(D, Z));
    __m128 twoA = _mm_add_ps(A, A);
    __m128 rcp2A = _mm_div_ps(ONE, _mm_blendv_ps(ONE, twoA, cone_ok));
    __m128 nB = _mm_sub_ps(Z, B);
    __m128 tf = _mm_mul_ps(_mm_sub_ps(nB, Q), rcp2A);
    __m128 yf = rlc_madd4(tf, dOdP, yp);
    __m128 lo_ok = _mm_and_ps(cone_ok, _mm_and_ps(_mm_cmpgt_ps(yf, ulpneg),
                                                  _mm_cmple_ps(yf, g)));
    __m128 t_cone_lo = _mm_blendv_ps(INF, tf, lo_ok);
    __m128 tb = _mm_mul_ps(_mm_add_ps(nB, Q), rcp2A);
    __m128 yb = rlc_madd4(tb, dOdP, yp);
    __m128 hi_ok = _mm_and_ps(cone_ok, _mm_and_ps(_mm_cmpgt_ps(yb, ulpneg),
                                                  _mm_cmple_ps(yb, g)));
    __m128 t_cone_hi = _mm_blendv_ps(NINF, tb, hi_ok);

    /* clip cone hits inside the neighbor cones */
    __m128 hlx = rlc_madd4(t_cone_lo, dirx, ox), hly = rlc_madd4(t_cone_lo, diry, oy),
           hlz = rlc_madd4(t_cone_lo, dirz, oz);
    __m128 clip_lo = _mm_or_ps(
        rlc_inside_capped_cone4(p0x, p0y, p0z, r0, pLx, pLy, pLz, rL, hlx, hly, hlz),
        rlc_inside_capped_cone4(p1x, p1y, p1z, r1, pRx, pRy, pRz, rR, hlx, hly, hlz));
    t_cone_lo = _mm_blendv_ps(t_cone_lo, INF, clip_lo);
    __m128 hhx = rlc_madd4(t_cone_hi, dirx, ox), hhy = rlc_madd4(t_cone_hi, diry, oy),
           hhz = rlc_madd4(t_cone_hi, dirz, oz);
    __m128 clip_hi = _mm_or_ps(
        rlc_inside_capped_cone4(p0x, p0y, p0z, r0, pLx, pLy, pLz, rL, hhx, hhy, hhz),
        rlc_inside_capped_cone4(p1x, p1y, p1z, r1, pRx, pRy, pRz, rR, hhx, hhy, hhz));
    t_cone_hi = _mm_blendv_ps(t_cone_hi, NINF, clip_hi);

    /* end sphere at p1 (cap past y>g), clipped by the next segment's cone */
    __m128 O1x = _mm_sub_ps(ox, p1x), O1y = _mm_sub_ps(oy, p1y),
           O1z = _mm_sub_ps(oz, p1z);
    __m128 O1dO = rlc_dot4(O1x, O1y, O1z, dirx, diry, dirz);
    __m128 O1O1 = rlc_dot4(O1x, O1y, O1z, O1x, O1y, O1z);
    __m128 h2 = _mm_sub_ps(_mm_mul_ps(O1dO, O1dO),
                           _mm_mul_ps(dOdO, _mm_sub_ps(O1O1, _mm_mul_ps(r1, r1))));
    __m128 h2ok = _mm_cmpge_ps(h2, Z);
    __m128 rhs1 = _mm_sqrt_ps(_mm_max_ps(h2, Z));
    __m128 nO1dO = _mm_sub_ps(Z, O1dO);
    __m128 sf = _mm_mul_ps(_mm_sub_ps(nO1dO, rhs1), rcp_dOdO);
    __m128 ysf = rlc_madd4(sf, dOdP, yp);
    __m128 hsfx = rlc_madd4(sf, dirx, ox), hsfy = rlc_madd4(sf, diry, oy),
           hsfz = rlc_madd4(sf, dirz, oz);
    __m128 sf_ok = _mm_andnot_ps(
        rlc_clipped_by_plane4(p1x, p1y, p1z, r1, pRx, pRy, pRz, rR, hsfx, hsfy, hsfz),
        _mm_and_ps(h2ok, _mm_cmpgt_ps(ysf, g)));
    __m128 t_sph1_lo = _mm_blendv_ps(INF, sf, sf_ok);
    __m128 sb = _mm_mul_ps(_mm_add_ps(nO1dO, rhs1), rcp_dOdO);
    __m128 ysb = rlc_madd4(sb, dOdP, yp);
    __m128 hsbx = rlc_madd4(sb, dirx, ox), hsby = rlc_madd4(sb, diry, oy),
           hsbz = rlc_madd4(sb, dirz, oz);
    __m128 sb_ok = _mm_andnot_ps(
        rlc_clipped_by_plane4(p1x, p1y, p1z, r1, pRx, pRy, pRz, rR, hsbx, hsby, hsbz),
        _mm_and_ps(h2ok, _mm_cmpgt_ps(ysb, g)));
    __m128 t_sph1_hi = _mm_blendv_ps(NINF, sb, sb_ok);

    /* begin sphere at p0, only where there is no left neighbor */
    __m128 isStart = _mm_cmpeq_ps(pLx, INF);
    __m128 O0x = _mm_sub_ps(ox, p0x), O0y = _mm_sub_ps(oy, p0y),
           O0z = _mm_sub_ps(oz, p0z);
    __m128 O0dO = rlc_dot4(O0x, O0y, O0z, dirx, diry, dirz);
    __m128 O0O0 = rlc_dot4(O0x, O0y, O0z, O0x, O0y, O0z);
    __m128 h2b = _mm_sub_ps(_mm_mul_ps(O0dO, O0dO),
                            _mm_mul_ps(dOdO, _mm_sub_ps(O0O0, _mm_mul_ps(r0, r0))));
    __m128 h2bok = _mm_and_ps(isStart, _mm_cmpge_ps(h2b, Z));
    __m128 rhs0 = _mm_sqrt_ps(_mm_max_ps(h2b, Z));
    __m128 nO0dO = _mm_sub_ps(Z, O0dO);
    __m128 b0f = _mm_mul_ps(_mm_sub_ps(nO0dO, rhs0), rcp_dOdO);
    __m128 t_sph0_lo = _mm_blendv_ps(
        INF, b0f, _mm_and_ps(h2bok, _mm_cmplt_ps(rlc_madd4(b0f, dOdP, yp), Z)));
    __m128 b0b = _mm_mul_ps(_mm_add_ps(nO0dO, rhs0), rcp_dOdO);
    __m128 t_sph0_hi = _mm_blendv_ps(
        NINF, b0b, _mm_and_ps(h2bok, _mm_cmplt_ps(rlc_madd4(b0b, dOdP, yp), Z)));

    /* CSG union; then kill lanes that miss a proper cone (scalar early-out) */
    __m128 lo = _mm_min_ps(t_cone_lo, _mm_min_ps(t_sph0_lo, t_sph1_lo));
    __m128 hi = _mm_max_ps(t_cone_hi, _mm_max_ps(t_sph0_hi, t_sph1_hi));
    __m128 lane_alive = _mm_or_ps(cone_ok, _mm_cmple_ps(g, Z));
    lo = _mm_blendv_ps(INF, lo, lane_alive);
    hi = _mm_blendv_ps(NINF, hi, lane_alive);

    __m128 tmin = sc->tmin;
    __m128 best = _mm_set1_ps(*best_t);
    __m128 glo = _mm_add_ps(dt, lo), ghi = _mm_add_ps(dt, hi);
    __m128 lo_v = _mm_and_ps(_mm_cmpneq_ps(lo, INF),
                             _mm_and_ps(_mm_cmpge_ps(glo, tmin), _mm_cmplt_ps(glo, best)));
    __m128 hi_v = _mm_and_ps(_mm_cmpneq_ps(hi, NINF),
                             _mm_and_ps(_mm_cmpge_ps(ghi, tmin), _mm_cmplt_ps(ghi, best)));
    __m128 any = _mm_or_ps(lo_v, hi_v);

    /* prim != NO_HIT (drops padding lanes) */
    __m128i primi = _mm_loadu_si128((const __m128i *)(const void *)blk->prim);
    __m128 prim_ok = _mm_castsi128_ps(_mm_xor_si128(
        _mm_cmpeq_epi32(primi, _mm_set1_epi32((int)0xFFFFFFFFu)), _mm_set1_epi32(-1)));
    __m128 hitmask = _mm_and_ps(any, prim_ok);
    int mask = _mm_movemask_ps(hitmask);
    if (!mask) return;

    __m128 tloc = _mm_blendv_ps(hi, lo, lo_v);
    __m128 tworld = _mm_add_ps(dt, tloc);
    /* u = clamp((yp + tloc*dOdP)/g): y<0 -> 0 (begin), y>g -> 1 (end), else y/g */
    __m128 yhit = rlc_madd4(tloc, dOdP, yp);
    __m128 u = _mm_div_ps(yhit, _mm_max_ps(g, _mm_set1_ps(1e-20f)));
    u = _mm_min_ps(ONE, _mm_max_ps(Z, u));

    _Alignas(16) float ta[4], ua[4];
    _Alignas(16) uint32_t pa[4];
    _mm_store_ps(ta, tworld);
    _mm_store_ps(ua, u);
    _mm_store_si128((__m128i *)(void *)pa, primi);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_prim = pa[lane];
        }
    }
}

/* Up to four round-linear segments given as points (xyz radius): the one
 * before, both ends, the one after. */
static inline void tri_rlc_points4_isect_sse(__m128 l[4], __m128 a[4], __m128 b[4],
                                             __m128 h[4], const uint32_t ids[4],
                                             const tri_sse_ctx *sc, float *best_t,
                                             float *best_u, uint32_t *best_prim) {
    _MM_TRANSPOSE4_PS(l[0], l[1], l[2], l[3]);
    _MM_TRANSPOSE4_PS(a[0], a[1], a[2], a[3]);
    _MM_TRANSPOSE4_PS(b[0], b[1], b[2], b[3]);
    _MM_TRANSPOSE4_PS(h[0], h[1], h[2], h[3]);
    lrt_rlc4 blk;
    _mm_storeu_ps(blk.p0x, a[0]); _mm_storeu_ps(blk.p0y, a[1]);
    _mm_storeu_ps(blk.p0z, a[2]); _mm_storeu_ps(blk.r0, a[3]);
    _mm_storeu_ps(blk.p1x, b[0]); _mm_storeu_ps(blk.p1y, b[1]);
    _mm_storeu_ps(blk.p1z, b[2]); _mm_storeu_ps(blk.r1, b[3]);
    _mm_storeu_ps(blk.pLx, l[0]); _mm_storeu_ps(blk.pLy, l[1]);
    _mm_storeu_ps(blk.pLz, l[2]); _mm_storeu_ps(blk.rL, l[3]);
    _mm_storeu_ps(blk.pRx, h[0]); _mm_storeu_ps(blk.pRy, h[1]);
    _mm_storeu_ps(blk.pRz, h[2]); _mm_storeu_ps(blk.rR, h[3]);
    memcpy(blk.prim, ids, sizeof(blk.prim));
    tri_rlc4_isect_sse(&blk, sc, best_t, best_u, best_prim);
}

/* One leaf of render-time cubic spans: the segments in reach, in order, go
 * through the round-linear test four at a time. */
static void tri_cubic_leaf_isect_sse(const lrt_tri_scene *s, const uint32_t *ids,
                                     uint32_t nblk, const tri_ray_ctx *rc,
                                     const tri_cubic_ray *cr, const tri_sse_ctx *sc,
                                     float *best_t, float *best_u,
                                     uint32_t *best_prim) {
    const uint32_t n = s->cubic_n;
    __m128 p[4][4]; /* [before, start, end, after][lane] */
    uint32_t prim[4];
    int np = 0;
    tri_cubic_view cv;
    for (uint32_t i = 0; i < nblk * 4u; i++) {
        if (ids[i] == LRT_TRI_NO_HIT ||
            !tri_cubic_view_span(s, ids[i], cr, rc->tmin, *best_t, 0.0f, &cv))
            continue;
        for (uint32_t g = 0; g < n; g += TRI_CUBIC_GROUP)
            for (uint32_t m = tri_cubic_reach(&cv, n, g); m; m &= m - 1u) {
                const uint32_t k = g + (uint32_t)lrt_ctz(m), id = ids[i] * n + k;
                _Alignas(16) float q[4];
                int a = 0;
                if (np > 0 && prim[np - 1] + 1u == id && k > 0u)
                    for (; a < 3; a++) p[a][np] = p[a + 1][np - 1];
                for (; a < 4; a++) {
                    tri_cubic_strand_point(s, ids[i], (int64_t)k + a - 1, q);
                    p[a][np] = _mm_load_ps(q);
                }
                prim[np++] = id;
                if (np == 4) {
                    tri_rlc_points4_isect_sse(p[0], p[1], p[2], p[3], prim, sc,
                                              best_t, best_u, best_prim);
                    np = 0;
                }
            }
    }
    if (!np) return;
    for (int k = np; k < 4; k++) {
        for (int a = 0; a < 4; a++) p[a][k] = p[a][0];
        prim[k] = LRT_TRI_NO_HIT;
    }
    tri_rlc_points4_isect_sse(p[0], p[1], p[2], p[3], prim, sc, best_t, best_u, best_prim);
}

/* One leaf of shared-point segments: gather the four points of each lane. */
static inline void tri_shared4_isect_sse(const lrt_tri_scene *s,
                                         const uint32_t *ids,
                                         const tri_sse_ctx *sc, float *best_t,
                                         float *best_u, uint32_t *best_prim) {
    const __m128 none = _mm_setr_ps(TRI_INF_F, TRI_INF_F, TRI_INF_F, 0.0f);
    __m128 l[4], a[4], b[4], h[4];
    for (int lane = 0; lane < 4; lane++) {
        const uint32_t i = ids[lane];
        if (i == LRT_TRI_NO_HIT) {
            a[lane] = b[lane] = _mm_setzero_ps();
            l[lane] = h[lane] = none;
            continue;
        }
        const float *p = &s->line_pts[(size_t)i * 4u];
        a[lane] = _mm_loadu_ps(p);
        b[lane] = _mm_loadu_ps(p + 4);
        l[lane] = tri_shared_starts(s, i) ? none : _mm_loadu_ps(p - 4);
        h[lane] = i + 2u >= s->line_npts || tri_shared_starts(s, i + 2u)
                      ? none : _mm_loadu_ps(p + 8);
    }
    tri_rlc_points4_isect_sse(l, a, b, h, ids, sc, best_t, best_u, best_prim);
}

/* ---- Round-linear curve traversal: SSE node tests + 4-wide cone leaves ---- */
static int tri_rlcurve_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                      lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_cubic_ray cr;
    cr.ready = 0;
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);

    float best_t = ray->tmax;
    float best_u = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            if (s->line_pts) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                for (uint32_t b = 0; b < nblk; b++)
                    tri_shared4_isect_sse(s, ids + b * 4u, &sc, &best_t, &best_u,
                                          &best_prim);
                continue;
            }
            if (s->cubic_cps) {
                const uint32_t *ids = (const uint32_t *)s->blocks + (size_t)blk0 * 4u;
                if (!cr.ready) tri_cubic_ray_setup(&rc, &cr);
                tri_cubic_leaf_isect_sse(s, ids, nblk, &rc, &cr, &sc, &best_t,
                                         &best_u, &best_prim);
                continue;
            }
            const lrt_rlc4 *blocks = (const lrt_rlc4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                tri_rlc4_isect_sse(&blocks[blk0 + b], &sc, &best_t, &best_u,
                                   &best_prim);
            }
            continue;
        }

        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }

    if (s->line_pts && best_prim != LRT_TRI_NO_HIT)
        best_prim = tri_shared_prim(s, best_prim);
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = 0.0f;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_rlcurve_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_cubic_ray cr;
    cr.ready = 0;
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_rlc4 *blocks = (const lrt_rlc4 *)s->blocks;
            if (s->cubic_cps && !cr.ready) tri_cubic_ray_setup(&rc, &cr);
            for (uint32_t b = 0; b < nblk; b++) {
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                if (s->line_pts)
                    tri_shared4_isect_sse(s, (const uint32_t *)s->blocks +
                                                 (size_t)(blk0 + b) * 4u,
                                          &sc, &t, &u, &prim);
                else if (s->cubic_cps)
                    tri_cubic_leaf_isect_sse(s, (const uint32_t *)s->blocks +
                                                    (size_t)(blk0 + b) * 4u,
                                             1u, &rc, &cr, &sc, &t, &u, &prim);
                else
                    tri_rlc4_isect_sse(&blocks[blk0 + b], &sc, &t, &u, &prim);
                if (prim != LRT_TRI_NO_HIT) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Point + flat-curve leaves: 4-wide SSE over the SoA blocks ------------ */

/* 4-wide point intersection (sphere / ray-facing disc / oriented disc). */
static inline void tri_point4_isect_sse(const lrt_point4 *blk,
                                        const tri_sse_ctx *sc, int point_type,
                                        float *best_t, float *best_u,
                                        uint32_t *best_prim) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    const __m128 Z = _mm_setzero_ps();
    const __m128 ONE = _mm_set1_ps(1.0f);
    __m128 dirx = sc->dirx, diry = sc->diry, dirz = sc->dirz;
    __m128 cx = _mm_loadu_ps(blk->cx), cy = _mm_loadu_ps(blk->cy),
           cz = _mm_loadu_ps(blk->cz), r = _mm_loadu_ps(blk->r);
    __m128 c0x = _mm_sub_ps(cx, sc->orgx), c0y = _mm_sub_ps(cy, sc->orgy),
           c0z = _mm_sub_ps(cz, sc->orgz);
    __m128 r2 = _mm_mul_ps(r, r);
    __m128 tmin = sc->tmin, best = _mm_set1_ps(*best_t);
    __m128 tcand;

    if (point_type == TRI_POINT_ORIENTED_DISC) {
        __m128 nx = _mm_loadu_ps(blk->nx), ny = _mm_loadu_ps(blk->ny),
               nz = _mm_loadu_ps(blk->nz);
        __m128 div = rlc_dot4(dirx, diry, dirz, nx, ny, nz);
        __m128 nonpar = _mm_cmpneq_ps(div, Z);
        __m128 divs = _mm_blendv_ps(ONE, div, nonpar);
        __m128 t = _mm_div_ps(rlc_dot4(c0x, c0y, c0z, nx, ny, nz), divs);
        __m128 hx = _mm_sub_ps(_mm_add_ps(sc->orgx, _mm_mul_ps(t, dirx)), cx);
        __m128 hy = _mm_sub_ps(_mm_add_ps(sc->orgy, _mm_mul_ps(t, diry)), cy);
        __m128 hz = _mm_sub_ps(_mm_add_ps(sc->orgz, _mm_mul_ps(t, dirz)), cz);
        __m128 dd = rlc_dot4(hx, hy, hz, hx, hy, hz);
        __m128 valid = _mm_and_ps(nonpar, _mm_and_ps(_mm_cmpge_ps(t, tmin),
                                                     _mm_cmplt_ps(t, best)));
        valid = _mm_and_ps(valid, _mm_cmplt_ps(dd, r2));
        tcand = _mm_blendv_ps(INF, t, valid);
    } else {
        __m128 dOdO = rlc_dot4(dirx, diry, dirz, dirx, diry, dirz);
        __m128 rd2 = _mm_div_ps(ONE, dOdO);
        __m128 proj = _mm_mul_ps(rlc_dot4(c0x, c0y, c0z, dirx, diry, dirz), rd2);
        __m128 px = _mm_sub_ps(c0x, _mm_mul_ps(proj, dirx));
        __m128 py = _mm_sub_ps(c0y, _mm_mul_ps(proj, diry));
        __m128 pz = _mm_sub_ps(c0z, _mm_mul_ps(proj, dirz));
        __m128 l2 = rlc_dot4(px, py, pz, px, py, pz);
        __m128 inside = _mm_cmple_ps(l2, r2);
        if (point_type == TRI_POINT_DISC) {
            __m128 valid = _mm_and_ps(inside, _mm_and_ps(_mm_cmpge_ps(proj, tmin),
                                                         _mm_cmplt_ps(proj, best)));
            tcand = _mm_blendv_ps(INF, proj, valid);
        } else { /* sphere: nearest root */
            __m128 td = _mm_sqrt_ps(_mm_max_ps(_mm_mul_ps(_mm_sub_ps(r2, l2), rd2), Z));
            __m128 tf = _mm_sub_ps(proj, td), tb = _mm_add_ps(proj, td);
            __m128 fok = _mm_and_ps(inside, _mm_and_ps(_mm_cmpge_ps(tf, tmin),
                                                       _mm_cmplt_ps(tf, best)));
            __m128 bok = _mm_and_ps(inside, _mm_and_ps(_mm_cmpge_ps(tb, tmin),
                                                       _mm_cmplt_ps(tb, best)));
            tcand = INF;
            tcand = _mm_blendv_ps(tcand, tb, bok);
            tcand = _mm_blendv_ps(tcand, tf, fok);
        }
    }

    __m128i primi = _mm_loadu_si128((const __m128i *)(const void *)blk->prim);
    __m128 prim_ok = _mm_castsi128_ps(_mm_xor_si128(
        _mm_cmpeq_epi32(primi, _mm_set1_epi32((int)0xFFFFFFFFu)), _mm_set1_epi32(-1)));
    __m128 hit = _mm_and_ps(_mm_cmpneq_ps(tcand, INF), prim_ok);
    int mask = _mm_movemask_ps(hit);
    if (!mask) return;
    _Alignas(16) float ta[4];
    _Alignas(16) uint32_t pa[4];
    _mm_store_ps(ta, tcand);
    _mm_store_si128((__m128i *)(void *)pa, primi);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = 0.0f;
            *best_prim = pa[lane];
        }
    }
}

/* 4-wide Moller-Trumbore on one ribbon triangle; returns t per lane (or +INF).
 * Double-sided; `bok` masks lanes whose ribbon is degenerate (ray || tangent). */
static inline __m128 tri_flat_tri_sse(__m128 ax, __m128 ay, __m128 az,
                                      __m128 e1x, __m128 e1y, __m128 e1z,
                                      __m128 e2x, __m128 e2y, __m128 e2z,
                                      const tri_sse_ctx *sc, __m128 best,
                                      __m128 bok) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    const __m128 Z = _mm_setzero_ps();
    const __m128 ONE = _mm_set1_ps(1.0f);
    __m128 dirx = sc->dirx, diry = sc->diry, dirz = sc->dirz;
    __m128 pvx = _mm_sub_ps(_mm_mul_ps(diry, e2z), _mm_mul_ps(dirz, e2y));
    __m128 pvy = _mm_sub_ps(_mm_mul_ps(dirz, e2x), _mm_mul_ps(dirx, e2z));
    __m128 pvz = _mm_sub_ps(_mm_mul_ps(dirx, e2y), _mm_mul_ps(diry, e2x));
    __m128 det = rlc_dot4(e1x, e1y, e1z, pvx, pvy, pvz);
    __m128 detok = tri_isect_det_parallel4(e1x, e1y, e1z, e2x, e2y, e2z, det);
    __m128 inv = _mm_div_ps(ONE, _mm_blendv_ps(ONE, det, detok));
    __m128 tvx = _mm_sub_ps(sc->orgx, ax), tvy = _mm_sub_ps(sc->orgy, ay),
           tvz = _mm_sub_ps(sc->orgz, az);
    __m128 u = _mm_mul_ps(rlc_dot4(tvx, tvy, tvz, pvx, pvy, pvz), inv);
    __m128 valid = _mm_and_ps(_mm_and_ps(detok, bok),
                              _mm_and_ps(_mm_cmpge_ps(u, Z), _mm_cmple_ps(u, ONE)));
    __m128 qvx = _mm_sub_ps(_mm_mul_ps(tvy, e1z), _mm_mul_ps(tvz, e1y));
    __m128 qvy = _mm_sub_ps(_mm_mul_ps(tvz, e1x), _mm_mul_ps(tvx, e1z));
    __m128 qvz = _mm_sub_ps(_mm_mul_ps(tvx, e1y), _mm_mul_ps(tvy, e1x));
    __m128 v = _mm_mul_ps(rlc_dot4(dirx, diry, dirz, qvx, qvy, qvz), inv);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(v, Z),
                                         _mm_cmple_ps(_mm_add_ps(u, v), ONE)));
    __m128 t = _mm_mul_ps(rlc_dot4(e2x, e2y, e2z, qvx, qvy, qvz), inv);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(t, sc->tmin),
                                         _mm_cmplt_ps(t, best)));
    return _mm_blendv_ps(INF, t, valid);
}

/* 4-wide flat (ribbon) curve intersection. */
static inline void tri_flat4_isect_sse(const lrt_flat4 *blk,
                                       const tri_sse_ctx *sc, float *best_t,
                                       float *best_u, uint32_t *best_prim) {
    const __m128 INF = _mm_set1_ps(TRI_INF_F);
    const __m128 Z = _mm_setzero_ps();
    const __m128 ONE = _mm_set1_ps(1.0f);
    __m128 dirx = sc->dirx, diry = sc->diry, dirz = sc->dirz;
    __m128 p0x = _mm_loadu_ps(blk->p0x), p0y = _mm_loadu_ps(blk->p0y),
           p0z = _mm_loadu_ps(blk->p0z), r0 = _mm_loadu_ps(blk->r0);
    __m128 p1x = _mm_loadu_ps(blk->p1x), p1y = _mm_loadu_ps(blk->p1y),
           p1z = _mm_loadu_ps(blk->p1z), r1 = _mm_loadu_ps(blk->r1);
    __m128 Tx = _mm_sub_ps(p1x, p0x), Ty = _mm_sub_ps(p1y, p0y),
           Tz = _mm_sub_ps(p1z, p0z);
    __m128 bx = _mm_sub_ps(_mm_mul_ps(Ty, dirz), _mm_mul_ps(Tz, diry));
    __m128 by = _mm_sub_ps(_mm_mul_ps(Tz, dirx), _mm_mul_ps(Tx, dirz));
    __m128 bz = _mm_sub_ps(_mm_mul_ps(Tx, diry), _mm_mul_ps(Ty, dirx));
    __m128 bl2 = rlc_dot4(bx, by, bz, bx, by, bz);
    __m128 bok = _mm_cmpgt_ps(bl2, _mm_set1_ps(1e-20f));
    __m128 invb = _mm_div_ps(ONE, _mm_sqrt_ps(_mm_max_ps(bl2, _mm_set1_ps(1e-30f))));
    bx = _mm_mul_ps(bx, invb); by = _mm_mul_ps(by, invb); bz = _mm_mul_ps(bz, invb);
    __m128 r0b_x = _mm_mul_ps(r0, bx), r0b_y = _mm_mul_ps(r0, by), r0b_z = _mm_mul_ps(r0, bz);
    __m128 r1b_x = _mm_mul_ps(r1, bx), r1b_y = _mm_mul_ps(r1, by), r1b_z = _mm_mul_ps(r1, bz);
    /* corners q0=p0+r0b, q1=p1+r1b, q2=p1-r1b, q3=p0-r0b */
    __m128 q0x = _mm_add_ps(p0x, r0b_x), q0y = _mm_add_ps(p0y, r0b_y), q0z = _mm_add_ps(p0z, r0b_z);
    __m128 q1x = _mm_add_ps(p1x, r1b_x), q1y = _mm_add_ps(p1y, r1b_y), q1z = _mm_add_ps(p1z, r1b_z);
    __m128 q2x = _mm_sub_ps(p1x, r1b_x), q2y = _mm_sub_ps(p1y, r1b_y), q2z = _mm_sub_ps(p1z, r1b_z);
    __m128 q3x = _mm_sub_ps(p0x, r0b_x), q3y = _mm_sub_ps(p0y, r0b_y), q3z = _mm_sub_ps(p0z, r0b_z);
    __m128 best = _mm_set1_ps(*best_t);
    /* triangle A = (q0,q1,q2), triangle B = (q0,q2,q3) */
    __m128 tA = tri_flat_tri_sse(q0x, q0y, q0z, _mm_sub_ps(q1x, q0x),
                                 _mm_sub_ps(q1y, q0y), _mm_sub_ps(q1z, q0z),
                                 _mm_sub_ps(q2x, q0x), _mm_sub_ps(q2y, q0y),
                                 _mm_sub_ps(q2z, q0z), sc, best, bok);
    __m128 tB = tri_flat_tri_sse(q0x, q0y, q0z, _mm_sub_ps(q2x, q0x),
                                 _mm_sub_ps(q2y, q0y), _mm_sub_ps(q2z, q0z),
                                 _mm_sub_ps(q3x, q0x), _mm_sub_ps(q3y, q0y),
                                 _mm_sub_ps(q3z, q0z), sc, best, bok);
    __m128 t = _mm_min_ps(tA, tB);
    __m128i primi = _mm_loadu_si128((const __m128i *)(const void *)blk->prim);
    __m128 prim_ok = _mm_castsi128_ps(_mm_xor_si128(
        _mm_cmpeq_epi32(primi, _mm_set1_epi32((int)0xFFFFFFFFu)), _mm_set1_epi32(-1)));
    __m128 hit = _mm_and_ps(_mm_cmpneq_ps(t, INF), prim_ok);
    int mask = _mm_movemask_ps(hit);
    if (!mask) return;
    /* u = clamp(dot(hit - p0, T)/|T|^2) along the segment */
    __m128 Tl2 = rlc_dot4(Tx, Ty, Tz, Tx, Ty, Tz);
    __m128 hpx = _mm_sub_ps(_mm_add_ps(sc->orgx, _mm_mul_ps(t, dirx)), p0x);
    __m128 hpy = _mm_sub_ps(_mm_add_ps(sc->orgy, _mm_mul_ps(t, diry)), p0y);
    __m128 hpz = _mm_sub_ps(_mm_add_ps(sc->orgz, _mm_mul_ps(t, dirz)), p0z);
    __m128 uu = _mm_div_ps(rlc_dot4(hpx, hpy, hpz, Tx, Ty, Tz),
                           _mm_max_ps(Tl2, _mm_set1_ps(1e-20f)));
    uu = _mm_min_ps(ONE, _mm_max_ps(Z, uu));
    _Alignas(16) float ta[4], ua[4];
    _Alignas(16) uint32_t pa[4];
    _mm_store_ps(ta, t);
    _mm_store_ps(ua, uu);
    _mm_store_si128((__m128i *)(void *)pa, primi);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_prim = pa[lane];
        }
    }
}

/* ---- Point + flat-curve traversal: SSE node tests + 4-wide SSE leaves ----- */
static int tri_point_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                    lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    const int ptype = s->point_type;
    float best_t = ray->tmax, best_u = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_point4 *blocks = (const lrt_point4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                if (ptype == TRI_POINT_ELLIPSE) {
                    const lrt_point4 *blk = &blocks[blk0 + b];
                    for (int lane = 0; lane < 4; ++lane) {
                        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
                        float t = best_t, u = 0.0f;
                        if (tri_point_isect_one(&rc, best_t, blk->cx[lane],
                                                blk->cy[lane], blk->cz[lane],
                                                blk->r[lane], blk->nx[lane],
                                                blk->ny[lane], blk->nz[lane],
                                                blk->ry[lane], blk->angle[lane],
                                                ptype, &t, &u)) {
                            best_t = t; best_u = u; best_prim = blk->prim[lane];
                        }
                    }
                } else {
                    tri_point4_isect_sse(&blocks[blk0 + b], &sc, ptype,
                                         &best_t, &best_u, &best_prim);
                }
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = 0.0f;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_point_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    const int ptype = s->point_type;
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            const lrt_point4 *blocks = (const lrt_point4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                if (ptype == TRI_POINT_ELLIPSE) {
                    const lrt_point4 *blk = &blocks[blk0 + b];
                    for (int lane = 0; lane < 4; ++lane) {
                        if (blk->prim[lane] == LRT_TRI_NO_HIT) continue;
                        float t = t_max, u = 0.0f;
                        if (tri_point_isect_one(&rc, t_max, blk->cx[lane],
                                                blk->cy[lane], blk->cz[lane],
                                                blk->r[lane], blk->nx[lane],
                                                blk->ny[lane], blk->nz[lane],
                                                blk->ry[lane], blk->angle[lane],
                                                ptype, &t, &u))
                            return 1;
                    }
                    continue;
                }
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                tri_point4_isect_sse(&blocks[blk0 + b], &sc, ptype, &t, &u, &prim);
                if (prim != LRT_TRI_NO_HIT) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

static int tri_flatcurve_intersect_bvh4(const lrt_tri_scene *s,
                                        const lrt_ray *ray, lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    float best_t = ray->tmax, best_u = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_flat4 *blocks = (const lrt_flat4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                tri_flat4_isect_sse(&blocks[blk0 + b], &sc, &best_t, &best_u,
                                    &best_prim);
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = 0.0f;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_flatcurve_occluded_bvh4(const lrt_tri_scene *s,
                                       const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            const lrt_flat4 *blocks = (const lrt_flat4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                tri_flat4_isect_sse(&blocks[blk0 + b], &sc, &t, &u, &prim);
                if (prim != LRT_TRI_NO_HIT) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* Evaluate ONE cubic (control points broadcast in C[16]) at 4 different u values
 * (lanes of `u`): position+radius P[4] and derivative dP[4], each a 4-lane vec. */
static inline void tri_bez_eval4u(const __m128 C[16], __m128 u, __m128 P[4],
                                  __m128 dP[4]) {
    const __m128 ONE = _mm_set1_ps(1.0f);
    __m128 u1 = _mm_sub_ps(ONE, u);
    __m128 u1u1 = _mm_mul_ps(u1, u1), uu = _mm_mul_ps(u, u);
    __m128 b0 = _mm_mul_ps(u1u1, u1);
    __m128 b1 = _mm_mul_ps(_mm_set1_ps(3.0f), _mm_mul_ps(u1u1, u));
    __m128 b2 = _mm_mul_ps(_mm_set1_ps(3.0f), _mm_mul_ps(u1, uu));
    __m128 b3 = _mm_mul_ps(uu, u);
    __m128 e0 = _mm_mul_ps(_mm_set1_ps(3.0f), u1u1);
    __m128 e1 = _mm_mul_ps(_mm_set1_ps(6.0f), _mm_mul_ps(u1, u));
    __m128 e2 = _mm_mul_ps(_mm_set1_ps(3.0f), uu);
    for (int c = 0; c < 4; c++) {
        __m128 C0 = C[c], C1 = C[4 + c], C2 = C[8 + c], C3 = C[12 + c];
        P[c] = _mm_add_ps(_mm_add_ps(_mm_mul_ps(b0, C0), _mm_mul_ps(b1, C1)),
                          _mm_add_ps(_mm_mul_ps(b2, C2), _mm_mul_ps(b3, C3)));
        __m128 d0 = _mm_sub_ps(C1, C0), d1 = _mm_sub_ps(C2, C1),
               d2 = _mm_sub_ps(C3, C2);
        dP[c] = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e0, d0), _mm_mul_ps(e1, d1)),
                           _mm_mul_ps(e2, d2));
    }
}

/* SIMD adaptive sweep of ONE Bezier curve: recursively split [0,1], evaluating 4
 * sub-intervals at a time (4-wide), pruning each whose bounding capsule the ray
 * misses, and refining the surviving leaf intervals with the scalar cone+Newton.
 * This vectorizes the broad phase that the scalar tri_bez_isect_one does one
 * interval at a time, so low pre-subdivision (K small) stays fast. */
static int tri_bez_sweep_sse(const float cp_world[16], const tri_ray_ctx *rc,
                             float best_t, float *t_out, float *u_out, int anyhit) {
    const __m128 Z = _mm_setzero_ps(), ONE = _mm_set1_ps(1.0f);
    float cpl[16];
    __m128 C[16];
    for (int k = 0; k < 4; k++)
        for (int c = 0; c < 4; c++) {
            float v = cp_world[k * 4 + c] - (c < 3 ? rc->org[c] : 0.0f);
            cpl[k * 4 + c] = v;
            C[k * 4 + c] = _mm_set1_ps(v);
        }
    const float dir[3] = {rc->dir[0], rc->dir[1], rc->dir[2]};
    __m128 dirx = _mm_set1_ps(dir[0]), diry = _mm_set1_ps(dir[1]),
           dirz = _mm_set1_ps(dir[2]);
    __m128 dOdO = _mm_set1_ps(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    const float tmin = rc->tmin;
    __m128 tmin4 = _mm_set1_ps(tmin);
    float best = best_t, bu = 0.0f;
    int hit = 0;

    enum { BEZ_SIMD_DEPTH = 3 }; /* 4^3 = 64 leaf intervals (adaptively pruned) */
    struct {
        float a, b;
        int depth;
    } stk[4 * BEZ_SIMD_DEPTH + 8];
    int sp = 0;
    stk[sp].a = 0.0f;
    stk[sp].b = 1.0f;
    stk[sp].depth = 0;
    sp++;
    while (sp > 0) {
        float a = stk[--sp].a, b = stk[sp].b;
        int depth = stk[sp].depth;
        float h = b - a, hw = h * 0.25f;
        __m128 best4 = _mm_set1_ps(best);
        __m128 us = _mm_setr_ps(a, a + hw, a + 2.0f * hw, a + 3.0f * hw);
        __m128 ue = _mm_add_ps(us, _mm_set1_ps(hw));
        __m128 PA[4], dPA[4], PB[4], dPB[4];
        tri_bez_eval4u(C, us, PA, dPA);
        tri_bez_eval4u(C, ue, PB, dPB);
        __m128 cx = _mm_sub_ps(PB[0], PA[0]), cy = _mm_sub_ps(PB[1], PA[1]),
               cz = _mm_sub_ps(PB[2], PA[2]);
        __m128 cl2 = rlc_dot4(cx, cy, cz, cx, cy, cz);
        __m128 invcl = _mm_div_ps(ONE, _mm_max_ps(cl2, _mm_set1_ps(1e-20f)));
        __m128 hw3 = _mm_set1_ps(hw / 3.0f);
        __m128 perp2 = Z;
        for (int e = 0; e < 2; e++) {
            __m128 mxp = e ? _mm_sub_ps(PB[0], _mm_mul_ps(dPB[0], hw3))
                           : _mm_add_ps(PA[0], _mm_mul_ps(dPA[0], hw3));
            __m128 myp = e ? _mm_sub_ps(PB[1], _mm_mul_ps(dPB[1], hw3))
                           : _mm_add_ps(PA[1], _mm_mul_ps(dPA[1], hw3));
            __m128 mzp = e ? _mm_sub_ps(PB[2], _mm_mul_ps(dPB[2], hw3))
                           : _mm_add_ps(PA[2], _mm_mul_ps(dPA[2], hw3));
            __m128 wx = _mm_sub_ps(mxp, PA[0]), wy = _mm_sub_ps(myp, PA[1]),
                   wz = _mm_sub_ps(mzp, PA[2]);
            __m128 tt = _mm_mul_ps(rlc_dot4(wx, wy, wz, cx, cy, cz), invcl);
            tt = _mm_min_ps(ONE, _mm_max_ps(Z, tt)); /* segment, not line (see scalar) */
            __m128 px = _mm_sub_ps(wx, _mm_mul_ps(tt, cx));
            __m128 py = _mm_sub_ps(wy, _mm_mul_ps(tt, cy));
            __m128 pz = _mm_sub_ps(wz, _mm_mul_ps(tt, cz));
            perp2 = _mm_max_ps(perp2, rlc_dot4(px, py, pz, px, py, pz));
        }
        __m128 maxperp = _mm_sqrt_ps(perp2);
        __m128 r1w = _mm_add_ps(PA[3], _mm_mul_ps(dPA[3], hw3));
        __m128 r2w = _mm_sub_ps(PB[3], _mm_mul_ps(dPB[3], hw3));
        __m128 rmax = _mm_max_ps(_mm_max_ps(PA[3], PB[3]), _mm_max_ps(r1w, r2w));
        __m128 rcap = _mm_add_ps(maxperp, _mm_max_ps(rmax, Z));
        __m128 rc2 = _mm_mul_ps(rcap, rcap);
        /* ray (org=0) vs segment PA..PB: closest distance <= rcap, t in range */
        __m128 w0x = _mm_sub_ps(Z, PA[0]), w0y = _mm_sub_ps(Z, PA[1]),
               w0z = _mm_sub_ps(Z, PA[2]);
        __m128 bb = rlc_dot4(dirx, diry, dirz, cx, cy, cz);
        __m128 dd = rlc_dot4(dirx, diry, dirz, w0x, w0y, w0z);
        __m128 eee = rlc_dot4(cx, cy, cz, w0x, w0y, w0z);
        __m128 den = _mm_sub_ps(_mm_mul_ps(dOdO, cl2), _mm_mul_ps(bb, bb));
        __m128 par = _mm_cmple_ps(den, _mm_set1_ps(1e-20f));
        __m128 invden = _mm_div_ps(ONE, _mm_max_ps(den, _mm_set1_ps(1e-20f)));
        __m128 ss = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(dOdO, eee), _mm_mul_ps(bb, dd)), invden);
        ss = _mm_blendv_ps(ss, Z, par);
        ss = _mm_min_ps(ONE, _mm_max_ps(Z, ss));
        __m128 inva = _mm_div_ps(ONE, _mm_max_ps(dOdO, _mm_set1_ps(1e-20f)));
        __m128 tr = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(bb, ss), dd), inva);
        tr = _mm_min_ps(best4, _mm_max_ps(tmin4, tr));
        __m128 invc = _mm_div_ps(ONE, _mm_max_ps(cl2, _mm_set1_ps(1e-20f)));
        ss = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(bb, tr), eee), invc);
        ss = _mm_min_ps(ONE, _mm_max_ps(Z, ss));
        __m128 gx = _mm_sub_ps(_mm_mul_ps(tr, dirx), _mm_add_ps(PA[0], _mm_mul_ps(ss, cx)));
        __m128 gy = _mm_sub_ps(_mm_mul_ps(tr, diry), _mm_add_ps(PA[1], _mm_mul_ps(ss, cy)));
        __m128 gz = _mm_sub_ps(_mm_mul_ps(tr, dirz), _mm_add_ps(PA[2], _mm_mul_ps(ss, cz)));
        __m128 fire = _mm_cmple_ps(rlc_dot4(gx, gy, gz, gx, gy, gz), rc2);
        int mask = _mm_movemask_ps(fire);
        if (!mask) continue;

        _Alignas(16) float usa[4], uea[4], pax[4], pay[4], paz[4], par_[4],
            pbx[4], pby[4], pbz[4], pbr[4], mpa[4], r1a[4], r2a[4];
        _mm_store_ps(usa, us);
        _mm_store_ps(uea, ue);
        _mm_store_ps(pax, PA[0]); _mm_store_ps(pay, PA[1]);
        _mm_store_ps(paz, PA[2]); _mm_store_ps(par_, PA[3]);
        _mm_store_ps(pbx, PB[0]); _mm_store_ps(pby, PB[1]);
        _mm_store_ps(pbz, PB[2]); _mm_store_ps(pbr, PB[3]);
        _mm_store_ps(mpa, maxperp);
        _mm_store_ps(r1a, r1w);
        _mm_store_ps(r2a, r2w);
        int leaf = (depth + 1 >= BEZ_SIMD_DEPTH);
        while (mask) {
            int L = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            if (leaf) {
                float u0 = usa[L], u1 = uea[L], hL = u1 - u0;
                float P0p[3] = {pax[L], pay[L], paz[L]};
                float P3p[3] = {pbx[L], pby[L], pbz[L]};
                float r0c = (par_[L] > r1a[L] ? par_[L] : r1a[L]);
                float r3c = (pbr[L] > r2a[L] ? pbr[L] : r2a[L]);
                r0c = (r0c > 0.0f ? r0c : 0.0f) + mpa[L];
                r3c = (r3c > 0.0f ? r3c : 0.0f) + mpa[L];
                if (r0c > 0.0f || r3c > 0.0f) {
                    float th, uh;
                    (void)hL;
                    if (tri_bez_leaf_solve(cpl, dir, tmin, best, u0, u1, P0p, r0c,
                                           P3p, r3c, &th, &uh, anyhit)) {
                        best = th;
                        bu = uh;
                        hit = 1;
                        if (anyhit) { sp = 0; break; }
                    }
                }
            } else {
                stk[sp].a = usa[L];
                stk[sp].b = uea[L];
                stk[sp].depth = depth + 1;
                sp++;
            }
        }
    }
    if (hit) {
        *t_out = best;
        *u_out = bu;
    }
    return hit;
}

/* ---- Bezier curve leaf: 4-wide broad phase over the block's 4 curves -------
 * The 4 curves share the runtime u-grid, so each sub-interval evaluates all 4
 * cubics 4-wide (SoA) and seeds them 4-wide with a bounding capsule. Only lanes
 * whose capsule the ray crosses pay the scalar Newton refinement, so misses (the
 * common BVH-leaf case) cost just the vectorized broad phase. */

static inline void tri_bez4_isect_sse(const lrt_bez4 *blk, const tri_ray_ctx *rc,
                                      const tri_sse_ctx *sc, float *best_t,
                                      float *best_u, uint32_t *best_prim, int anyhit) {
    const __m128 Z = _mm_setzero_ps();
    const __m128 ONE = _mm_set1_ps(1.0f);
    __m128 dirx = sc->dirx, diry = sc->diry, dirz = sc->dirz;
    __m128 orgx = sc->orgx, orgy = sc->orgy, orgz = sc->orgz;
    __m128 tmin = sc->tmin;
    __m128 best4 = _mm_set1_ps(*best_t);
    __m128 dOdO = rlc_dot4(dirx, diry, dirz, dirx, diry, dirz);

    /* control points (B0=cp0=curve(0), B3=cp3=curve(1); B1,B2 = inner CPs). */
    __m128 B0x = _mm_loadu_ps(blk->b0x), B0y = _mm_loadu_ps(blk->b0y),
           B0z = _mm_loadu_ps(blk->b0z), r0 = _mm_loadu_ps(blk->b0r);
    __m128 B1x = _mm_loadu_ps(blk->b1x), B1y = _mm_loadu_ps(blk->b1y),
           B1z = _mm_loadu_ps(blk->b1z), r1 = _mm_loadu_ps(blk->b1r);
    __m128 B2x = _mm_loadu_ps(blk->b2x), B2y = _mm_loadu_ps(blk->b2y),
           B2z = _mm_loadu_ps(blk->b2z), r2 = _mm_loadu_ps(blk->b2r);
    __m128 B3x = _mm_loadu_ps(blk->b3x), B3y = _mm_loadu_ps(blk->b3y),
           B3z = _mm_loadu_ps(blk->b3z), r3 = _mm_loadu_ps(blk->b3r);
    __m128i primi = _mm_loadu_si128((const __m128i *)(const void *)blk->prim);
    __m128 prim_ok = _mm_castsi128_ps(_mm_xor_si128(
        _mm_cmpeq_epi32(primi, _mm_set1_epi32((int)0xFFFFFFFFu)),
        _mm_set1_epi32(-1)));

    /* Conservative whole-curve bounding CAPSULE around the chord LINE (much
     * tighter than a sphere, so far fewer lanes survive to the scalar sweep).
     * Axis extended to the control-point projection range + max radius (so a
     * folded polygon / the radius-along-axis can't escape the caps); radius =
     * max perpendicular CP distance + max CP radius. Numerically robust for the
     * very short pre-subdivided arcs: the axial parameter is formed as
     * (dot(m,n) + t*dot(dir,n)) / L with UNIT n and divided by L only at the end
     * (O(dist) terms cancelling to O(L)), NOT md = dot(m,d)/L^2 (which is
     * O(dist/L) and cancels catastrophically). Fired lanes are bit-identical to
     * the scalar leaf. */
    __m128 chx = _mm_sub_ps(B3x, B0x), chy = _mm_sub_ps(B3y, B0y),
           chz = _mm_sub_ps(B3z, B0z);
    __m128 cl2 = rlc_dot4(chx, chy, chz, chx, chy, chz);
    __m128 rcpcl = _mm_div_ps(ONE, _mm_sqrt_ps(_mm_max_ps(cl2, _mm_set1_ps(1e-20f))));
    __m128 nx = _mm_mul_ps(chx, rcpcl), ny = _mm_mul_ps(chy, rcpcl),
           nz = _mm_mul_ps(chz, rcpcl); /* unit chord direction */
    __m128 pmin = Z, pmax = Z, maxperp = Z;
    __m128 maxr = _mm_max_ps(_mm_max_ps(r0, r1), _mm_max_ps(r2, r3));
    {
        __m128 cpx[4] = {B0x, B1x, B2x, B3x};
        __m128 cpy[4] = {B0y, B1y, B2y, B3y};
        __m128 cpz[4] = {B0z, B1z, B2z, B3z};
        for (int k = 0; k < 4; k++) {
            __m128 wx = _mm_sub_ps(cpx[k], B0x), wy = _mm_sub_ps(cpy[k], B0y),
                   wz = _mm_sub_ps(cpz[k], B0z);
            __m128 proj = rlc_dot4(wx, wy, wz, nx, ny, nz);
            pmin = _mm_min_ps(pmin, proj);
            pmax = _mm_max_ps(pmax, proj);
            __m128 perp2 =
                _mm_sub_ps(rlc_dot4(wx, wy, wz, wx, wy, wz), _mm_mul_ps(proj, proj));
            maxperp = _mm_max_ps(maxperp, _mm_sqrt_ps(_mm_max_ps(perp2, Z)));
        }
    }
    __m128 mr = _mm_max_ps(maxr, Z);
    __m128 rcap = _mm_add_ps(maxperp, mr);
    __m128 rc2 = _mm_mul_ps(rcap, rcap);
    pmin = _mm_sub_ps(pmin, mr); /* tube extends +-maxr along the axis */
    pmax = _mm_add_ps(pmax, mr);
    __m128 A0x = _mm_add_ps(B0x, _mm_mul_ps(pmin, nx));
    __m128 A0y = _mm_add_ps(B0y, _mm_mul_ps(pmin, ny));
    __m128 A0z = _mm_add_ps(B0z, _mm_mul_ps(pmin, nz));
    __m128 L = _mm_sub_ps(pmax, pmin);

    /* Fire if the ray (t in [tmin, best]) comes within rcap of the axis SEGMENT
     * A0..A1. Robust closest ray-segment distance (handles any orientation incl.
     * exactly parallel - the cylinder's roots/axial param degenerate there and
     * silently under-fired). E = A1 - A0 = n*L. */
    __m128 Ex = _mm_mul_ps(nx, L), Ey = _mm_mul_ps(ny, L), Ez = _mm_mul_ps(nz, L);
    __m128 w0x = _mm_sub_ps(orgx, A0x), w0y = _mm_sub_ps(orgy, A0y),
           w0z = _mm_sub_ps(orgz, A0z);
    __m128 a = dOdO;                                       /* D.D */
    __m128 b = rlc_dot4(dirx, diry, dirz, Ex, Ey, Ez);    /* D.E */
    __m128 cc = _mm_mul_ps(L, L);                          /* E.E */
    __m128 d = rlc_dot4(dirx, diry, dirz, w0x, w0y, w0z); /* D.w0 */
    __m128 ee = rlc_dot4(Ex, Ey, Ez, w0x, w0y, w0z);      /* E.w0 */
    __m128 denom = _mm_sub_ps(_mm_mul_ps(a, cc), _mm_mul_ps(b, b));
    __m128 par = _mm_cmple_ps(denom, _mm_set1_ps(1e-20f)); /* parallel-ish */
    __m128 invden = _mm_div_ps(ONE, _mm_max_ps(denom, _mm_set1_ps(1e-20f)));
    /* ss along the segment (parallel -> 0, refined by the clamp dance) */
    __m128 ss = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(a, ee), _mm_mul_ps(b, d)), invden);
    ss = _mm_blendv_ps(ss, Z, par);
    ss = _mm_min_ps(ONE, _mm_max_ps(Z, ss));
    /* tr along the ray for this ss, clamped to the live range */
    __m128 inva = _mm_div_ps(ONE, _mm_max_ps(a, _mm_set1_ps(1e-20f)));
    __m128 tr = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(b, ss), d), inva);
    tr = _mm_min_ps(best4, _mm_max_ps(tmin, tr));
    /* recompute ss for that tr */
    __m128 invc = _mm_div_ps(ONE, _mm_max_ps(cc, _mm_set1_ps(1e-20f)));
    ss = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(b, tr), ee), invc);
    ss = _mm_min_ps(ONE, _mm_max_ps(Z, ss));
    __m128 px = _mm_add_ps(orgx, _mm_mul_ps(tr, dirx));
    __m128 py = _mm_add_ps(orgy, _mm_mul_ps(tr, diry));
    __m128 pz = _mm_add_ps(orgz, _mm_mul_ps(tr, dirz));
    __m128 qx = _mm_add_ps(A0x, _mm_mul_ps(ss, Ex));
    __m128 qy = _mm_add_ps(A0y, _mm_mul_ps(ss, Ey));
    __m128 qz = _mm_add_ps(A0z, _mm_mul_ps(ss, Ez));
    __m128 gx = _mm_sub_ps(px, qx), gy = _mm_sub_ps(py, qy), gz = _mm_sub_ps(pz, qz);
    __m128 dist2 = rlc_dot4(gx, gy, gz, gx, gy, gz);
    __m128 fire = _mm_and_ps(_mm_cmple_ps(dist2, rc2), prim_ok);
    int mask = _mm_movemask_ps(fire);
    if (!mask) return;

    /* exact scalar Bezier sweep on the few surviving lanes */
    const float *src[16] = {blk->b0x, blk->b0y, blk->b0z, blk->b0r,
                            blk->b1x, blk->b1y, blk->b1z, blk->b1r,
                            blk->b2x, blk->b2y, blk->b2z, blk->b2r,
                            blk->b3x, blk->b3y, blk->b3z, blk->b3r};
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        float cp[16];
        for (int k = 0; k < 16; k++) cp[k] = src[k][lane];
        float t, u;
        if (tri_bez_sweep_sse(cp, rc, *best_t, &t, &u, anyhit)) {
            *best_t = t;
            *best_u = u;
            *best_prim = blk->prim[lane];
            if (anyhit) return;
        }
    }
}

/* ---- Bezier curve traversal: SSE node tests, 4-wide leaves ---------------- */
static int tri_bezcurve_intersect_bvh4(const lrt_tri_scene *s,
                                       const lrt_ray *ray, lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    float best_t = ray->tmax, best_u = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_bez4 *blocks = (const lrt_bez4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                tri_bez4_isect_sse(&blocks[blk0 + b], &rc, &sc, &best_t, &best_u,
                                   &best_prim, 0);
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = 0.0f;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_bezcurve_occluded_bvh4(const lrt_tri_scene *s,
                                      const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            const lrt_bez4 *blocks = (const lrt_bez4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                float t = t_max, u = 0.0f;
                uint32_t prim = LRT_TRI_NO_HIT;
                tri_bez4_isect_sse(&blocks[blk0 + b], &rc, &sc, &t, &u, &prim, 1);
                if (prim != LRT_TRI_NO_HIT) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Sphere (analytic) traversal: SSE node tests + 4-wide ray-sphere ----- */

/* 4-wide ray-sphere over one sphere block; updates best hit in place. dir is
 * not normalized so t stays in |dir| units. */
static inline void tri_block_isect_sph_sse(const lrt_sph4 *blk,
                                           const tri_sse_ctx *sc,
                                           const tri_ray_ctx *rc, float *best_t,
                                           float *best_u, float *best_v,
                                           uint32_t *best_prim) {
    __m128 cx = _mm_load_ps(blk->cx), cy = _mm_load_ps(blk->cy),
           cz = _mm_load_ps(blk->cz), r = _mm_load_ps(blk->r);
    __m128 ocx = _mm_sub_ps(sc->orgx, cx);
    __m128 ocy = _mm_sub_ps(sc->orgy, cy);
    __m128 ocz = _mm_sub_ps(sc->orgz, cz);
    __m128 a = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sc->dirx, sc->dirx),
                                     _mm_mul_ps(sc->diry, sc->diry)),
                          _mm_mul_ps(sc->dirz, sc->dirz));
    __m128 b = _mm_add_ps(_mm_add_ps(_mm_mul_ps(ocx, sc->dirx),
                                     _mm_mul_ps(ocy, sc->diry)),
                          _mm_mul_ps(ocz, sc->dirz));
    __m128 c = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ocx, ocx),
                                                _mm_mul_ps(ocy, ocy)),
                                     _mm_mul_ps(ocz, ocz)),
                          _mm_mul_ps(r, r));
    __m128 disc = _mm_sub_ps(_mm_mul_ps(b, b), _mm_mul_ps(a, c));
    __m128 valid = _mm_and_ps(_mm_cmpgt_ps(r, _mm_setzero_ps()),
                              _mm_cmpge_ps(disc, _mm_setzero_ps()));
    if (!_mm_movemask_ps(valid)) return;
    __m128 sq = _mm_sqrt_ps(_mm_max_ps(disc, _mm_setzero_ps()));
    __m128 inv_a = _mm_div_ps(_mm_set1_ps(1.0f), a);
    __m128 negb = _mm_sub_ps(_mm_setzero_ps(), b);
    __m128 t0 = _mm_mul_ps(_mm_sub_ps(negb, sq), inv_a);
    __m128 t1 = _mm_mul_ps(_mm_add_ps(negb, sq), inv_a);
    __m128 bt = _mm_set1_ps(*best_t);
    __m128 in0 = _mm_and_ps(_mm_cmpge_ps(t0, sc->tmin), _mm_cmplt_ps(t0, bt));
    __m128 in1 = _mm_and_ps(_mm_cmpge_ps(t1, sc->tmin), _mm_cmplt_ps(t1, bt));
    __m128 ok = _mm_and_ps(valid, _mm_or_ps(in0, in1));
    if (!_mm_movemask_ps(ok)) return;
    __m128 t = _mm_blendv_ps(t1, t0, in0); /* near root if it qualifies */
    __m128 tsel = _mm_blendv_ps(_mm_set1_ps(TRI_INF_F), t, ok);
    float ta[4];
    _mm_storeu_ps(ta, tsel);
    int mask = _mm_movemask_ps(_mm_cmplt_ps(tsel, bt));
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_prim = blk->prim[lane];
            float rr = blk->r[lane];
            float nx = (rc->org[0] - blk->cx[lane] + ta[lane] * rc->dir[0]) / rr;
            float ny = (rc->org[1] - blk->cy[lane] + ta[lane] * rc->dir[1]) / rr;
            float nz = (rc->org[2] - blk->cz[lane] + ta[lane] * rc->dir[2]) / rr;
            float cl = ny < -1.0f ? -1.0f : (ny > 1.0f ? 1.0f : ny);
            *best_u = atan2f(nz, nx) * TRI_INV_2PI + 0.5f;
            *best_v = acosf(cl) * TRI_INV_PI;
        }
    }
}

static inline int tri_block_occluded_sph_sse(const lrt_sph4 *blk,
                                             const tri_sse_ctx *sc,
                                             __m128 tmax) {
    __m128 cx = _mm_load_ps(blk->cx), cy = _mm_load_ps(blk->cy),
           cz = _mm_load_ps(blk->cz), r = _mm_load_ps(blk->r);
    __m128 ocx = _mm_sub_ps(sc->orgx, cx);
    __m128 ocy = _mm_sub_ps(sc->orgy, cy);
    __m128 ocz = _mm_sub_ps(sc->orgz, cz);
    __m128 a = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sc->dirx, sc->dirx),
                                     _mm_mul_ps(sc->diry, sc->diry)),
                          _mm_mul_ps(sc->dirz, sc->dirz));
    __m128 b = _mm_add_ps(_mm_add_ps(_mm_mul_ps(ocx, sc->dirx),
                                     _mm_mul_ps(ocy, sc->diry)),
                          _mm_mul_ps(ocz, sc->dirz));
    __m128 c = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ocx, ocx),
                                                _mm_mul_ps(ocy, ocy)),
                                     _mm_mul_ps(ocz, ocz)),
                          _mm_mul_ps(r, r));
    __m128 disc = _mm_sub_ps(_mm_mul_ps(b, b), _mm_mul_ps(a, c));
    __m128 valid = _mm_and_ps(_mm_cmpgt_ps(r, _mm_setzero_ps()),
                              _mm_cmpge_ps(disc, _mm_setzero_ps()));
    if (!_mm_movemask_ps(valid)) return 0;
    __m128 sq = _mm_sqrt_ps(_mm_max_ps(disc, _mm_setzero_ps()));
    __m128 inv_a = _mm_div_ps(_mm_set1_ps(1.0f), a);
    __m128 negb = _mm_sub_ps(_mm_setzero_ps(), b);
    __m128 t0 = _mm_mul_ps(_mm_sub_ps(negb, sq), inv_a);
    __m128 t1 = _mm_mul_ps(_mm_add_ps(negb, sq), inv_a);
    __m128 in0 = _mm_and_ps(_mm_cmpge_ps(t0, sc->tmin), _mm_cmple_ps(t0, tmax));
    __m128 in1 = _mm_and_ps(_mm_cmpge_ps(t1, sc->tmin), _mm_cmple_ps(t1, tmax));
    return _mm_movemask_ps(_mm_and_ps(valid, _mm_or_ps(in0, in1))) != 0;
}

static int tri_sphere_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                     lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_sph4 *blocks = (const lrt_sph4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                tri_block_isect_sph_sse(&blocks[blk0 + b], &sc, &rc, &best_t,
                                        &best_u, &best_v, &best_prim);
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_sphere_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_sph4 *blocks = (const lrt_sph4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                if (tri_block_occluded_sph_sse(&blocks[blk0 + b], &sc, tmax4))
                    return 1;
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- User (custom) geometry traversal: SSE node + box pretest + callback -- */

/* 4-wide AABB test of one user leaf block; returns lane mask of boxes the ray
 * pierces within t_best (same math as tri_bvh4_slab_sse on the leaf arrays). */
static inline int tri_user_box_mask_sse(const lrt_user4 *blk,
                                        const tri_sse_ctx *sc, __m128 t_best) {
#if LRT_TRI_HAS_AVX2 && !defined(LRT_TRI_SLAB_ROBUST)
    __m128 tlx = _mm_fmsub_ps(_mm_load_ps(blk->lo_x), sc->invdx, sc->oinvx);
    __m128 thx = _mm_fmsub_ps(_mm_load_ps(blk->hi_x), sc->invdx, sc->oinvx);
    __m128 tly = _mm_fmsub_ps(_mm_load_ps(blk->lo_y), sc->invdy, sc->oinvy);
    __m128 thy = _mm_fmsub_ps(_mm_load_ps(blk->hi_y), sc->invdy, sc->oinvy);
    __m128 tlz = _mm_fmsub_ps(_mm_load_ps(blk->lo_z), sc->invdz, sc->oinvz);
    __m128 thz = _mm_fmsub_ps(_mm_load_ps(blk->hi_z), sc->invdz, sc->oinvz);
#else
    __m128 tlx =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->lo_x), sc->orgx), sc->invdx);
    __m128 thx =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->hi_x), sc->orgx), sc->invdx);
    __m128 tly =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->lo_y), sc->orgy), sc->invdy);
    __m128 thy =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->hi_y), sc->orgy), sc->invdy);
    __m128 tlz =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->lo_z), sc->orgz), sc->invdz);
    __m128 thz =
        _mm_mul_ps(_mm_sub_ps(_mm_load_ps(blk->hi_z), sc->orgz), sc->invdz);
#endif
    __m128 tnear = _mm_max_ps(
        _mm_max_ps(TRI_SLAB_TN_PS(tlx, thx), TRI_SLAB_TN_PS(tly, thy)),
        _mm_max_ps(TRI_SLAB_TN_PS(tlz, thz), sc->tmin));
    __m128 tfar = _mm_min_ps(
        _mm_min_ps(_mm_max_ps(tlx, thx), _mm_max_ps(tly, thy)),
        _mm_min_ps(_mm_max_ps(tlz, thz), t_best));
    return _mm_movemask_ps(_mm_cmple_ps(tnear, tfar));
}

static int tri_user_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_user4 *blocks = (const lrt_user4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                const lrt_user4 *blk = &blocks[blk0 + b];
                int m = tri_user_box_mask_sse(blk, &sc, _mm_set1_ps(best_t));
                while (m) {
                    int lane = lrt_ctz((unsigned)m);
                    m &= m - 1;
                    uint32_t pid = blk->prim[lane];
                    if (pid == LRT_TRI_NO_HIT) continue;
                    lrt_ray q = {{rc.org[0], rc.org[1], rc.org[2]},
                                 ray->tmin,
                                 {rc.dir[0], rc.dir[1], rc.dir[2]},
                                 best_t};
                    float t, u, v;
                    if (s->user_isect(&q, pid, s->user_ptr, &t, &u, &v) &&
                        t >= ray->tmin && t < best_t) {
                        best_t = t;
                        best_u = u;
                        best_v = v;
                        best_prim = pid;
                    }
                }
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_user_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_user4 *blocks = (const lrt_user4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                const lrt_user4 *blk = &blocks[blk0 + b];
                int m = tri_user_box_mask_sse(blk, &sc, tmax4);
                while (m) {
                    int lane = lrt_ctz((unsigned)m);
                    m &= m - 1;
                    uint32_t pid = blk->prim[lane];
                    if (pid == LRT_TRI_NO_HIT) continue;
                    lrt_ray q = {{rc.org[0], rc.org[1], rc.org[2]},
                                 ray->tmin,
                                 {rc.dir[0], rc.dir[1], rc.dir[2]},
                                 t_max};
                    if (s->user_occ) {
                        if (s->user_occ(&q, pid, s->user_ptr)) return 1;
                    } else {
                        float t, u, v;
                        if (s->user_isect(&q, pid, s->user_ptr, &t, &u, &v) &&
                            t >= ray->tmin && t <= t_max)
                            return 1;
                    }
                }
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Quantized-triangle traversal: SSE node tests + scalar decoded leaf -- */
static int tri_qtri_intersect_bvh4(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 og[3], sg[3];
    if (s->qfmt == LRT_QTRI_Q16)
        for (int a = 0; a < 3; a++) {
            og[a] = _mm_set1_ps(s->qgrid_org[a]);
            sg[a] = _mm_set1_ps(s->qgrid_scale[a]);
        }
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            for (uint32_t b = 0; b < nblk; b++) {
                void *blk = tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
                if (s->qfmt == LRT_QTRI_Q8)
                    tri_qtri8_isect_sse((const lrt_qtri8 *)blk, &sc, &best_t,
                                        &best_u, &best_v, &best_prim);
                else if (s->qfmt == LRT_QTRI_Q16)
                    tri_qtri16_isect_sse((const lrt_qtri16 *)blk, &sc, og, sg,
                                         &best_t, &best_u, &best_v, &best_prim);
                else
                    tri_qtri_block_isect(s, blk, &rc, &best_t, &best_u, &best_v,
                                         &best_prim);
            }
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, _mm_set1_ps(best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        uint8_t perm = n->perm[rc.octant];
        for (int p = 3; p >= 0; p--) {
            int slot = (perm >> (2 * p)) & 3;
            if (!(mask & (1 << slot))) continue;
            tri_prefetch_ref(s, n->child[slot], 4);
            stack[sp].ref = n->child[slot];
            stack[sp].tnear = tnear[slot];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_qtri_occluded_bvh4(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_sse_ctx sc;
    tri_sse_setup(&rc, &sc);
    __m128 tmax4 = _mm_set1_ps(ray->tmax);
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++)
                if (tri_qtri_block_occluded(
                        s, tri_block_ptr(s->blocks, blk0 + b, s->block_stride),
                        &rc, t_max))
                    return 1;
            continue;
        }
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &sc, tmax4, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- Software-pipelined batch traversal (BVH4/SSE) -----------------------
 *
 * Incoherent single-ray traversal is bound by the latency of one dependent
 * node fetch per step. Keeping TRI_PIPE_WIDTH rays in flight per thread and
 * advancing each by one node/leaf visit per turn overlaps one ray's cache
 * miss with the others' compute, like a software MIMD pipeline. Results are
 * identical to the single-ray kernel (each ray runs the same algorithm).
 */
/* 8 rays in flight per thread: measured peak on Zen 1 (K sweep 2..32 gave
 * 1.55/1.91/2.19/2.25/2.19/2.00 Mrays/s for K=2/4/8/12/16/32 at 710k tris). */
#ifndef TRI_PIPE_WIDTH
#define TRI_PIPE_WIDTH 8
#endif

typedef struct tri_pipe4_state {
    tri_ray_ctx rc;
    tri_sse_ctx sc;
    float best_t, best_u, best_v;
    uint32_t best_prim;
    lrt_hit *hit;
    int sp;
    tri_stack_entry stack[TRI_STACK_SIZE];
#if defined(LRT_TRI_WATERTIGHT_TRI)
    tri_woop4_ctx wc;
    int wc_ready;
#endif
} tri_pipe4_state;

static inline void tri_pipe4_init(const lrt_tri_scene *s, tri_pipe4_state *st,
                                  const lrt_ray *ray, lrt_hit *hit) {
    (void)s;
    tri_ray_setup(ray, &st->rc);
    tri_sse_setup(&st->rc, &st->sc);
#if defined(LRT_TRI_WATERTIGHT_TRI)
    st->wc_ready = 0; /* lazy: set up at the first leaf */
#endif
    st->best_t = ray->tmax;
    st->best_u = 0.0f;
    st->best_v = 0.0f;
    st->best_prim = LRT_TRI_NO_HIT;
    st->hit = hit;
    st->stack[0].ref = s->root;
    st->stack[0].tnear = st->rc.tmin;
    st->sp = 1;
}

/* Advance one node or leaf visit; returns 0 once the ray is finished. */
static inline int tri_pipe4_step(const lrt_tri_scene *s, tri_pipe4_state *st) {
    while (st->sp > 0) {
        tri_stack_entry e = st->stack[--st->sp];
        if (e.tnear >= st->best_t) continue; /* culled pops cost no turn */
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri4 *blocks = (const lrt_tri4 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#if defined(LRT_TRI_WATERTIGHT_TRI)
                if (s->wblk) {
                    if (!st->wc_ready) {
                        tri_woop4_setup(&st->rc, &st->wc);
                        st->wc_ready = 1;
                    }
                    tri_woop4_block(s->wblk + (size_t)(blk0 + b) * 40, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 40 + 36),
                                    &st->wc, &st->best_t, &st->best_u, &st->best_v, &st->best_prim);
                    continue;
                }
#endif
                tri_block_isect_sse(&blocks[blk0 + b], &st->sc, &st->best_t,
                                    &st->best_u, &st->best_v, &st->best_prim);
            }
            return 1;
        }

        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
        _Alignas(16) float tnear[4];
        int mask = tri_bvh4_slab_sse(n, &st->sc, _mm_set1_ps(st->best_t), tnear);
        mask &= (1 << n->nchildren) - 1;
        /* Exact tnear ordering: when latency-bound, the insertion sort hides
         * behind cache misses and the tighter order saves whole node visits
         * (measured better than the octant table here, unlike the coherent
         * single-ray kernel). */
        uint32_t hit_ref[4];
        float hit_tn[4];
        int nhit = 0;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 4);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            st->stack[st->sp].ref = hit_ref[i];
            st->stack[st->sp].tnear = hit_tn[i];
            st->sp++;
        }
        return 1;
    }
    return 0;
}

static inline void tri_pipe4_finish(tri_pipe4_state *st) {
    st->hit->t = st->best_prim != LRT_TRI_NO_HIT ? st->best_t : 0.0f;
    st->hit->u = st->best_u;
    st->hit->v = st->best_v;
    st->hit->prim_id = st->best_prim;
}

static void tri_intersect1N_bvh4_sse(const lrt_tri_scene *s,
                                     const lrt_ray *rays, lrt_hit *hits,
                                     size_t n) {
    if (n < TRI_PIPE_WIDTH * 2u) {
        for (size_t i = 0; i < n; i++) {
            tri_intersect_bvh4_sse(s, &rays[i], &hits[i]);
        }
        return;
    }
    tri_pipe4_state st[TRI_PIPE_WIDTH]; /* ~66KB of thread stack */
    size_t next = 0;
    unsigned alive = 0;
    for (int k = 0; k < TRI_PIPE_WIDTH; k++) {
        tri_pipe4_init(s, &st[k], &rays[next], &hits[next]);
        next++;
        alive |= 1u << k;
    }
    while (alive) {
        for (int k = 0; k < TRI_PIPE_WIDTH; k++) {
            if (!(alive & (1u << k))) continue;
            if (!tri_pipe4_step(s, &st[k])) {
                tri_pipe4_finish(&st[k]);
                if (next < n) {
                    tri_pipe4_init(s, &st[k], &rays[next], &hits[next]);
                    next++;
                } else {
                    alive &= ~(1u << k);
                }
            }
        }
    }
}

/* Pipelined any-hit: same scheme, simpler state (no best-hit tracking, a
 * ref-only stack, terminate the ray on its first confirmed hit). */
typedef struct tri_pipeocc4_state {
    tri_ray_ctx rc;
    tri_sse_ctx sc;
    __m128 tmax4;
    uint8_t *out;
    int sp;
    uint32_t stack[TRI_STACK_SIZE];
#if defined(LRT_TRI_WATERTIGHT_TRI)
    tri_woop4_ctx wc;
    int wc_ready;
#endif
} tri_pipeocc4_state;

static inline void tri_pipeocc4_init(const lrt_tri_scene *s,
                                     tri_pipeocc4_state *st,
                                     const lrt_ray *ray, uint8_t *out) {
    tri_ray_setup(ray, &st->rc);
    tri_sse_setup(&st->rc, &st->sc);
#if defined(LRT_TRI_WATERTIGHT_TRI)
    st->wc_ready = 0; /* lazy: set up at the first leaf */
#endif
    st->tmax4 = _mm_set1_ps(ray->tmax);
    st->out = out;
    st->stack[0] = s->root;
    st->sp = 1;
}

/* Returns 0 when the ray is finished (*st->out already written). */
static inline int tri_pipeocc4_step(const lrt_tri_scene *s,
                                    tri_pipeocc4_state *st) {
    if (st->sp <= 0) {
        *st->out = 0;
        return 0;
    }
    uint32_t ref = st->stack[--st->sp];
    if (TRI_REF_IS_LEAF(ref)) {
        uint32_t blk0 = TRI_REF_BLOCK(ref);
        uint32_t nblk = TRI_REF_NBLOCKS(ref);
        const lrt_tri4 *blocks = (const lrt_tri4 *)s->blocks;
        for (uint32_t b = 0; b < nblk; b++) {
#if defined(LRT_TRI_WATERTIGHT_TRI)
        if (s->wblk) {
            if (!st->wc_ready) {
                tri_woop4_setup(&st->rc, &st->wc);
                st->wc_ready = 1;
            }
            if (tri_woop4_block_occ(s->wblk + (size_t)(blk0 + b) * 40, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 40 + 36), &st->wc,
                                    _mm_cvtss_f32(st->tmax4))) {
                *st->out = 1;
                return 0;
            }
            continue;
        }
#endif
            if (tri_block_occluded_sse(&blocks[blk0 + b], &st->sc, st->tmax4)) {
                *st->out = 1;
                return 0;
            }
        }
        return 1;
    }
    const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(ref)];
    _Alignas(16) float tnear[4];
    int mask = tri_bvh4_slab_sse(n, &st->sc, st->tmax4, tnear);
    mask &= (1 << n->nchildren) - 1;
    while (mask) {
        int i = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        tri_prefetch_ref(s, n->child[i], 4);
        st->stack[st->sp++] = n->child[i];
    }
    return 1;
}

static void tri_occluded1N_bvh4_sse(const lrt_tri_scene *s,
                                    const lrt_ray *rays, uint8_t *occluded,
                                    size_t n) {
    if (n < TRI_PIPE_WIDTH * 2u) {
        for (size_t i = 0; i < n; i++) {
            occluded[i] = (uint8_t)tri_occluded_bvh4_sse(s, &rays[i]);
        }
        return;
    }
    tri_pipeocc4_state st[TRI_PIPE_WIDTH];
    size_t next = 0;
    unsigned alive = 0;
    for (int k = 0; k < TRI_PIPE_WIDTH; k++) {
        tri_pipeocc4_init(s, &st[k], &rays[next], &occluded[next]);
        next++;
        alive |= 1u << k;
    }
    while (alive) {
        for (int k = 0; k < TRI_PIPE_WIDTH; k++) {
            if (!(alive & (1u << k))) continue;
            if (!tri_pipeocc4_step(s, &st[k])) {
                if (next < n) {
                    tri_pipeocc4_init(s, &st[k], &rays[next], &occluded[next]);
                    next++;
                } else {
                    alive &= ~(1u << k);
                }
            }
        }
    }
}

#endif /* LRT_TRI_HAS_SSE4 */

/* ------------------------------------------------------------------------- */
/* AVX2 kernels (BVH8). Leaf blocks remain 4-wide SSE.                       */
/* ------------------------------------------------------------------------- */
#if LRT_TRI_HAS_AVX2

typedef struct tri_avx_ctx {
    __m256 orgx, orgy, orgz;
    __m256 invdx, invdy, invdz;
    __m256 oinvx, oinvy, oinvz;
    __m256 dirx, diry, dirz;
    __m256 tmin;
} tri_avx_ctx;

static inline void tri_avx_setup(const tri_ray_ctx *rc, tri_avx_ctx *ac) {
    ac->orgx = _mm256_set1_ps(rc->org[0]);
    ac->orgy = _mm256_set1_ps(rc->org[1]);
    ac->orgz = _mm256_set1_ps(rc->org[2]);
#ifdef LRT_TRI_SLAB_ROBUST
    ac->invdx = _mm256_set1_ps(rc->sinv[0]);
    ac->invdy = _mm256_set1_ps(rc->sinv[1]);
    ac->invdz = _mm256_set1_ps(rc->sinv[2]);
#else
    ac->invdx = _mm256_set1_ps(rc->invd[0]);
    ac->invdy = _mm256_set1_ps(rc->invd[1]);
    ac->invdz = _mm256_set1_ps(rc->invd[2]);
#endif
    ac->oinvx = _mm256_set1_ps(rc->oinv[0]);
    ac->oinvy = _mm256_set1_ps(rc->oinv[1]);
    ac->oinvz = _mm256_set1_ps(rc->oinv[2]);
    ac->dirx = _mm256_set1_ps(rc->dir[0]);
    ac->diry = _mm256_set1_ps(rc->dir[1]);
    ac->dirz = _mm256_set1_ps(rc->dir[2]);
    ac->tmin = _mm256_set1_ps(rc->tmin);
}

/* Leaf arithmetic: FMA by default; under LRT_TRI_BITEXACT the scalar
 * tri_isect_lane evaluation order (no FMA, left-associated dot), so the AVX2
 * leaf is bit-identical to the scalar oracle. */
#ifdef LRT_TRI_BITEXACT
#define TRI_X8(a, b, c, d) _mm256_sub_ps(_mm256_mul_ps(a, b), _mm256_mul_ps(c, d))
#define TRI_DOT8(a1, b1, a2, b2, a3, b3) \
    _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(a1, b1), _mm256_mul_ps(a2, b2)), _mm256_mul_ps(a3, b3))
#else
#define TRI_X8(a, b, c, d) _mm256_fmsub_ps(a, b, _mm256_mul_ps(c, d))
#define TRI_DOT8(a1, b1, a2, b2, a3, b3) \
    _mm256_fmadd_ps(a1, b1, _mm256_fmadd_ps(a2, b2, _mm256_mul_ps(a3, b3)))
#endif

#ifdef LRT_TRI_WATERTIGHT_TRI
#define TWLT(a, b) _mm256_cmp_ps(a, b, _CMP_LT_OQ)
#define TWGT(a, b) _mm256_cmp_ps(a, b, _CMP_GT_OQ)
#define TWGE(a, b) _mm256_cmp_ps(a, b, _CMP_GE_OQ)
#define TWNEQ(a, b) _mm256_cmp_ps(a, b, _CMP_NEQ_UQ)
/* SIMD watertight leaf (8 lanes): tri_woop_one's operations in its order (no
 * FMA, same association), so every lane is bit-identical to the scalar test
 * and the formal results (tri_woop_one_refines, woop_no_gap_bits) carry over.
 * Comparisons keep the scalar NaN behaviour: ordered <, >, >=, and an
 * unordered != for `det == 0 -> reject`. The closest lane is the minimum t,
 * lowest lane on ties, which is what the scalar lane loop with a strict
 * `t < best` update returns. */
typedef struct tri_woop8_ctx {
    __m256 sx, sy, sz, ox, oy, oz, tmin;
    int kx, ky, kz;
} tri_woop8_ctx;
static inline void tri_woop8_setup(const tri_ray_ctx *rc, tri_woop8_ctx *w) {
    const float *d = rc->dir, *o = rc->org;
    float a0 = copysignf(d[0], 1.0f), a1 = copysignf(d[1], 1.0f), a2 = copysignf(d[2], 1.0f);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    int kx = kz + 1;
    if (kx == 3) kx = 0;
    int ky = kx + 1;
    if (ky == 3) ky = 0;
    if (d[kz] < 0.0f) {
        int t = kx;
        kx = ky;
        ky = t;
    }
    w->kx = kx;
    w->ky = ky;
    w->kz = kz;
    w->sx = _mm256_set1_ps(d[kx] / d[kz]);
    w->sy = _mm256_set1_ps(d[ky] / d[kz]);
    w->sz = _mm256_set1_ps(1.0f / d[kz]);
    w->ox = _mm256_set1_ps(o[kx]);
    w->oy = _mm256_set1_ps(o[ky]);
    w->oz = _mm256_set1_ps(o[kz]);
    w->tmin = _mm256_set1_ps(rc->tmin);
}
/* Lane mask of accepted hits in [tmin, best). */
static inline int tri_woop8_lanes(const float *wb, const uint32_t *ids,
                                  const tri_woop8_ctx *w, float best, __m256 *tt_o,
                                  __m256 *ve_o, __m256 *we_o, __m256 *det_o) {
    const int kx = w->kx, ky = w->ky, kz = w->kz;
    __m256 ax = _mm256_sub_ps(_mm256_loadu_ps(wb + (0 + kx) * 8), w->ox), ay = _mm256_sub_ps(_mm256_loadu_ps(wb + (0 + ky) * 8), w->oy),
       az = _mm256_sub_ps(_mm256_loadu_ps(wb + (0 + kz) * 8), w->oz);
    __m256 bx = _mm256_sub_ps(_mm256_loadu_ps(wb + (3 + kx) * 8), w->ox), by = _mm256_sub_ps(_mm256_loadu_ps(wb + (3 + ky) * 8), w->oy),
       bz = _mm256_sub_ps(_mm256_loadu_ps(wb + (3 + kz) * 8), w->oz);
    __m256 cx = _mm256_sub_ps(_mm256_loadu_ps(wb + (6 + kx) * 8), w->ox), cy = _mm256_sub_ps(_mm256_loadu_ps(wb + (6 + ky) * 8), w->oy),
       cz = _mm256_sub_ps(_mm256_loadu_ps(wb + (6 + kz) * 8), w->oz);
    ax = _mm256_sub_ps(ax, _mm256_mul_ps(w->sx, az));
    ay = _mm256_sub_ps(ay, _mm256_mul_ps(w->sy, az));
    bx = _mm256_sub_ps(bx, _mm256_mul_ps(w->sx, bz));
    by = _mm256_sub_ps(by, _mm256_mul_ps(w->sy, bz));
    cx = _mm256_sub_ps(cx, _mm256_mul_ps(w->sx, cz));
    cy = _mm256_sub_ps(cy, _mm256_mul_ps(w->sy, cz));
    __m256 ue = _mm256_sub_ps(_mm256_mul_ps(cx, by), _mm256_mul_ps(cy, bx));
    __m256 ve = _mm256_sub_ps(_mm256_mul_ps(ax, cy), _mm256_mul_ps(ay, cx));
    __m256 we = _mm256_sub_ps(_mm256_mul_ps(bx, ay), _mm256_mul_ps(by, ax));
    __m256 z = _mm256_setzero_ps();
    __m256 neg = _mm256_or_ps(_mm256_or_ps(TWLT(ue, z), TWLT(ve, z)), TWLT(we, z));
    __m256 pos = _mm256_or_ps(_mm256_or_ps(TWGT(ue, z), TWGT(ve, z)), TWGT(we, z));
    __m256 det = _mm256_add_ps(_mm256_add_ps(ue, ve), we);
    {
        /* no lane passes the edge-sign / det test: skip the divide (same
         * result, the t range test below can only reject further) */
        int em = _mm256_movemask_ps(_mm256_andnot_ps(_mm256_and_ps(neg, pos), _mm256_cmp_ps(det, z, _CMP_NEQ_UQ)));
        if (!em) {
            *tt_o = *ve_o = *we_o = *det_o = z;
            return 0;
        }
    }
    __m256 num = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(ue, _mm256_mul_ps(w->sz, az)), _mm256_mul_ps(ve, _mm256_mul_ps(w->sz, bz))), _mm256_mul_ps(we, _mm256_mul_ps(w->sz, cz)));
    __m256 tt = _mm256_div_ps(num, det);
    __m256 ok = _mm256_andnot_ps(_mm256_and_ps(neg, pos), TWNEQ(det, z));
    ok = _mm256_and_ps(ok, _mm256_and_ps(TWGE(tt, w->tmin), TWLT(tt, _mm256_set1_ps(best))));
    int m = _mm256_movemask_ps(ok);
    for (int l = 0; l < 8; l++)
        if (ids[l] == LRT_TRI_NO_HIT) m &= ~(1 << l);
    *tt_o = tt;
    *ve_o = ve;
    *we_o = we;
    *det_o = det;
    return m;
}
static inline void tri_woop8_block(const float *wb, const uint32_t *ids,
                                   const tri_woop8_ctx *w, float *best_t,
                                   float *best_u, float *best_v, uint32_t *best_prim) {
    __m256 tt, ve, we, det;
    int m = tri_woop8_lanes(wb, ids, w, *best_t, &tt, &ve, &we, &det);
    if (!m) return;
    _Alignas(32) float T[8], V[8], WW[8], D[8];
    _mm256_store_ps(T, tt);
    _mm256_store_ps(V, ve);
    _mm256_store_ps(WW, we);
    _mm256_store_ps(D, det);
    int bl = -1;
    float bt = *best_t;
    for (int l = 0; l < 8; l++)
        if (((m >> l) & 1) && T[l] < bt) {
            bt = T[l];
            bl = l;
        }
    *best_t = bt;
    *best_u = V[bl] / D[bl];
    *best_v = WW[bl] / D[bl];
    *best_prim = ids[bl];
}
static inline int tri_woop8_block_occ(const float *wb, const uint32_t *ids,
                                      const tri_woop8_ctx *w, float tmax) {
    __m256 tt, ve, we, det;
    return tri_woop8_lanes(wb, ids, w, tmax, &tt, &ve, &we, &det) != 0;
}
#undef TWLT
#undef TWGT
#undef TWGE
#undef TWNEQ
#endif

/* 8-wide SoA Moller-Trumbore over one lrt_tri8 block. Updates best in place. */
static inline void tri_block_isect_avx(const lrt_tri8 *blk,
                                       const tri_avx_ctx *ac, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    __m256 e1x = _mm256_load_ps(blk->e1x), e1y = _mm256_load_ps(blk->e1y),
           e1z = _mm256_load_ps(blk->e1z);
    __m256 e2x = _mm256_load_ps(blk->e2x), e2y = _mm256_load_ps(blk->e2y),
           e2z = _mm256_load_ps(blk->e2z);

    __m256 px = TRI_X8(ac->diry, e2z, ac->dirz, e2y);
    __m256 py = TRI_X8(ac->dirz, e2x, ac->dirx, e2z);
    __m256 pz = TRI_X8(ac->dirx, e2y, ac->diry, e2x);

    __m256 det = TRI_DOT8(e1x, px, e1y, py, e1z, pz);
    __m256 valid = tri_isect_det_parallel8(e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!_mm256_movemask_ps(valid)) return;

    __m256 inv_det = _mm256_div_ps(_mm256_set1_ps(1.0f), det);

    __m256 tvx = _mm256_sub_ps(ac->orgx, _mm256_load_ps(blk->v0x));
    __m256 tvy = _mm256_sub_ps(ac->orgy, _mm256_load_ps(blk->v0y));
    __m256 tvz = _mm256_sub_ps(ac->orgz, _mm256_load_ps(blk->v0z));

    __m256 u = _mm256_mul_ps(
        TRI_DOT8(tvx, px, tvy, py, tvz, pz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(u, _mm256_setzero_ps(), _CMP_GE_OQ));
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(u, _mm256_set1_ps(1.0f), _CMP_LE_OQ));
    if (!_mm256_movemask_ps(valid)) return;

    __m256 qx = TRI_X8(tvy, e1z, tvz, e1y);
    __m256 qy = TRI_X8(tvz, e1x, tvx, e1z);
    __m256 qz = TRI_X8(tvx, e1y, tvy, e1x);

    __m256 v = _mm256_mul_ps(
        TRI_DOT8(ac->dirx, qx, ac->diry, qy, ac->dirz, qz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(v, _mm256_setzero_ps(), _CMP_GE_OQ));
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(_mm256_add_ps(u, v),
                                               _mm256_set1_ps(1.0f), _CMP_LE_OQ));
    if (!_mm256_movemask_ps(valid)) return;

    __m256 t = _mm256_mul_ps(
        TRI_DOT8(e2x, qx, e2y, qy, e2z, qz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(t, ac->tmin, _CMP_GE_OQ));
    valid = _mm256_and_ps(valid,
                          _mm256_cmp_ps(t, _mm256_set1_ps(*best_t), _CMP_LT_OQ));
    int mask = _mm256_movemask_ps(valid);
    if (!mask) return;

    _Alignas(32) float ta[8], ua[8], va[8];
    _mm256_store_ps(ta, t);
    _mm256_store_ps(ua, u);
    _mm256_store_ps(va, v);
    while (mask) {
        int lane = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_v = va[lane];
            *best_prim = blk->prim_id[lane];
        }
    }
}

/* Any-hit variant. */
static inline int tri_block_occluded_avx(const lrt_tri8 *blk,
                                         const tri_avx_ctx *ac, __m256 tmax) {
    __m256 e1x = _mm256_load_ps(blk->e1x), e1y = _mm256_load_ps(blk->e1y),
           e1z = _mm256_load_ps(blk->e1z);
    __m256 e2x = _mm256_load_ps(blk->e2x), e2y = _mm256_load_ps(blk->e2y),
           e2z = _mm256_load_ps(blk->e2z);
    __m256 px = TRI_X8(ac->diry, e2z, ac->dirz, e2y);
    __m256 py = TRI_X8(ac->dirz, e2x, ac->dirx, e2z);
    __m256 pz = TRI_X8(ac->dirx, e2y, ac->diry, e2x);
    __m256 det = TRI_DOT8(e1x, px, e1y, py, e1z, pz);
    __m256 valid = tri_isect_det_parallel8(e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!_mm256_movemask_ps(valid)) return 0;
    __m256 inv_det = _mm256_div_ps(_mm256_set1_ps(1.0f), det);
    __m256 tvx = _mm256_sub_ps(ac->orgx, _mm256_load_ps(blk->v0x));
    __m256 tvy = _mm256_sub_ps(ac->orgy, _mm256_load_ps(blk->v0y));
    __m256 tvz = _mm256_sub_ps(ac->orgz, _mm256_load_ps(blk->v0z));
    __m256 u = _mm256_mul_ps(
        TRI_DOT8(tvx, px, tvy, py, tvz, pz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(u, _mm256_setzero_ps(), _CMP_GE_OQ));
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(u, _mm256_set1_ps(1.0f), _CMP_LE_OQ));
    if (!_mm256_movemask_ps(valid)) return 0;
    __m256 qx = TRI_X8(tvy, e1z, tvz, e1y);
    __m256 qy = TRI_X8(tvz, e1x, tvx, e1z);
    __m256 qz = TRI_X8(tvx, e1y, tvy, e1x);
    __m256 v = _mm256_mul_ps(
        TRI_DOT8(ac->dirx, qx, ac->diry, qy, ac->dirz, qz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(v, _mm256_setzero_ps(), _CMP_GE_OQ));
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(_mm256_add_ps(u, v),
                                               _mm256_set1_ps(1.0f), _CMP_LE_OQ));
    if (!_mm256_movemask_ps(valid)) return 0;
    __m256 t = _mm256_mul_ps(
        TRI_DOT8(e2x, qx, e2y, qy, e2z, qz),
        inv_det);
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(t, ac->tmin, _CMP_GE_OQ));
    /* half-open [tmin, tmax), like the scalar leaf (tri_isect_lane: tt >= t_best
     * rejects) and every closest-hit / GPU path; this was <= (closed), so SIMD
     * any-hit counted a blocker exactly at tmax (found by bvhcheck). */
    valid = _mm256_and_ps(valid, _mm256_cmp_ps(t, tmax, _CMP_LT_OQ));
    return _mm256_movemask_ps(valid) != 0;
}

static inline int tri_bvh8_slab_avx(const lrt_bvh8_node *n,
                                    const tri_avx_ctx *ac, __m256 t_best,
                                    float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    __m256 tlx = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->lo_x), ac->orgx), ac->invdx);
    __m256 thx = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->hi_x), ac->orgx), ac->invdx);
    __m256 tly = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->lo_y), ac->orgy), ac->invdy);
    __m256 thy = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->hi_y), ac->orgy), ac->invdy);
    __m256 tlz = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->lo_z), ac->orgz), ac->invdz);
    __m256 thz = _mm256_mul_ps(_mm256_sub_ps(_mm256_load_ps(n->hi_z), ac->orgz), ac->invdz);
#else
    __m256 tlx = _mm256_fmsub_ps(_mm256_load_ps(n->lo_x), ac->invdx, ac->oinvx);
    __m256 thx = _mm256_fmsub_ps(_mm256_load_ps(n->hi_x), ac->invdx, ac->oinvx);
    __m256 tly = _mm256_fmsub_ps(_mm256_load_ps(n->lo_y), ac->invdy, ac->oinvy);
    __m256 thy = _mm256_fmsub_ps(_mm256_load_ps(n->hi_y), ac->invdy, ac->oinvy);
    __m256 tlz = _mm256_fmsub_ps(_mm256_load_ps(n->lo_z), ac->invdz, ac->oinvz);
    __m256 thz = _mm256_fmsub_ps(_mm256_load_ps(n->hi_z), ac->invdz, ac->oinvz);
#endif
    __m256 tnear = _mm256_max_ps(
        _mm256_max_ps(TRI_SLAB_TN_PS256(tlx, thx), TRI_SLAB_TN_PS256(tly, thy)),
        _mm256_max_ps(TRI_SLAB_TN_PS256(tlz, thz), ac->tmin));
    __m256 tfar = _mm256_min_ps(
        _mm256_min_ps(_mm256_max_ps(tlx, thx), _mm256_max_ps(tly, thy)),
        _mm256_min_ps(_mm256_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm256_mul_ps(tfar, _mm256_set1_ps(TRI_SLAB_K));
#endif
    _mm256_store_ps(tnear_out, tnear);
    return _mm256_movemask_ps(_mm256_cmp_ps(tnear, tfar, _CMP_LE_OQ));
}

static int tri_intersect_bvh8_avx2(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_EXACT_NEAREST
    tri_exn_ctx xc;
    tri_exn_setup(s, &rc, &xc);
#endif
    tri_avx_ctx ac;
    tri_avx_setup(&rc, &ac);
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop8_ctx wc;
    int wc_ready = 0; /* lazy: rays that reach no leaf skip the setup */
#endif

    float best_t = ray->tmax;
    float best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    if (!wc_ready) {
                        tri_woop8_setup(&rc, &wc);
                        wc_ready = 1;
                    }
                    tri_woop8_block(s->wblk + (size_t)(blk0 + b) * 80, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 80 + 72),
                                    &wc, &best_t, &best_u, &best_v, &best_prim);
                    continue;
                }
#endif
                tri_block_isect_avx(&blocks[blk0 + b], &ac, &best_t, &best_u,
                                    &best_v, &best_prim);
            }
            continue;
        }

        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(e.ref)];
        _Alignas(32) float tnear[8];
        int mask = tri_bvh8_slab_avx(n, &ac, _mm256_set1_ps(TRI_CULL_T(best_t, ray->tmax)), tnear);
#ifdef LRT_TRI_EXACT_NEAREST
        for (int k = 0; k < 8; k++)
            tnear[k] = TRI_EXN_KEY(&xc, n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y, n->hi_z, k, rc.tmin);
#else
        for (int k = 0; k < 8; k++) tnear[k] = TRI_PUSH_TN(tnear[k], rc.tmin);
#endif
        mask &= (1 << n->nchildren) - 1;
        uint32_t hit_ref[8];
        float hit_tn[8];
        int nhit = 0;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_bvh8_avx2(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_avx_ctx ac;
    tri_avx_setup(&rc, &ac);
    __m256 tmax8 = _mm256_set1_ps(ray->tmax);
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop8_ctx wc;
    int wc_ready = 0; /* lazy: rays that reach no leaf skip the setup */
#endif

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    if (!wc_ready) {
                        tri_woop8_setup(&rc, &wc);
                        wc_ready = 1;
                    }
                    if (tri_woop8_block_occ(s->wblk + (size_t)(blk0 + b) * 80,
                                            (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 80 + 72),
                                            &wc, ray->tmax))
                        return 1;
                    continue;
                }
#endif
                if (tri_block_occluded_avx(&blocks[blk0 + b], &ac, tmax8)) {
                    return 1;
                }
            }
            continue;
        }
        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(ref)];
        _Alignas(32) float tnear[8];
        int mask = tri_bvh8_slab_avx(n, &ac, tmax8, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 8);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

#ifdef LRT_TRI_SLAB_ROBUST
#define TRI_Q8F(arr) _mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(const void *)(arr))))
/* Robust slab on 8 decoded child boxes (bound = node_org + q*scale, the same
 * float decode as tri_bvh8q_decode): (bound - org) * sinv, NaN-dropping
 * operand order (see tri_slab_scalar). Used by every quantized AVX2 node
 * format under LRT_TRI_SLAB_ROBUST instead of the clamped FMA plane form. */
static inline int tri_slab8_robust_q(const float org3[3], const float scale3[3],
                                     __m256 qlx, __m256 qhx, __m256 qly, __m256 qhy,
                                     __m256 qlz, __m256 qhz, const tri_ray_ctx *rc,
                                     __m256 tmin8, __m256 t_best, float *tnear_out) {
#define TRI_DQ(q, a) _mm256_add_ps(_mm256_set1_ps(org3[a]), _mm256_mul_ps(q, _mm256_set1_ps(scale3[a])))
#define TRI_PL(b, a) _mm256_mul_ps(_mm256_sub_ps(b, _mm256_set1_ps(rc->org[a])), _mm256_set1_ps(rc->sinv[a]))
    __m256 tlx = TRI_PL(TRI_DQ(qlx, 0), 0), thx = TRI_PL(TRI_DQ(qhx, 0), 0);
    __m256 tly = TRI_PL(TRI_DQ(qly, 1), 1), thy = TRI_PL(TRI_DQ(qhy, 1), 1);
    __m256 tlz = TRI_PL(TRI_DQ(qlz, 2), 2), thz = TRI_PL(TRI_DQ(qhz, 2), 2);
#undef TRI_DQ
#undef TRI_PL
    __m256 tnear = _mm256_max_ps(
        _mm256_max_ps(_mm256_min_ps(thx, tlx), _mm256_min_ps(thy, tly)),
        _mm256_max_ps(_mm256_min_ps(thz, tlz), tmin8));
    __m256 tfar = _mm256_min_ps(
        _mm256_min_ps(_mm256_max_ps(tlx, thx), _mm256_max_ps(tly, thy)),
        _mm256_min_ps(_mm256_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm256_mul_ps(tfar, _mm256_set1_ps(TRI_SLAB_K));
#endif
    _mm256_store_ps(tnear_out, tnear);
    return _mm256_movemask_ps(_mm256_cmp_ps(tnear, tfar, _CMP_LE_OQ));
}
#endif

/* Quantized-node slab: decode 8-bit child bounds on the fly. With
 * s = scale*invd and b = (org_node - org_ray)*invd per axis, each plane is
 * t = q * s + b (one cvt + fma per plane). invd is clamped to +/-1e18 at ray
 * setup, so s and b stay finite and no 0*inf NaN can appear. */
static inline int tri_bvh8q_slab_avx(const lrt_bvh8q_node *n,
                                     const tri_ray_ctx *rc, __m256 tmin8,
                                     __m256 t_best, float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    return tri_slab8_robust_q(n->org, n->scale, TRI_Q8F(n->qlo_x), TRI_Q8F(n->qhi_x), TRI_Q8F(n->qlo_y), TRI_Q8F(n->qhi_y), TRI_Q8F(n->qlo_z), TRI_Q8F(n->qhi_z), rc, tmin8, t_best, tnear_out);
#endif
    __m256 sx = _mm256_set1_ps(n->scale[0] * rc->invd[0]);
    __m256 sy = _mm256_set1_ps(n->scale[1] * rc->invd[1]);
    __m256 sz = _mm256_set1_ps(n->scale[2] * rc->invd[2]);
    __m256 bx = _mm256_set1_ps((n->org[0] - rc->org[0]) * rc->invd[0]);
    __m256 by = _mm256_set1_ps((n->org[1] - rc->org[1]) * rc->invd[1]);
    __m256 bz = _mm256_set1_ps((n->org[2] - rc->org[2]) * rc->invd[2]);

#define TRI_Q8_LOAD(arr) \
    _mm256_cvtepi32_ps(_mm256_cvtepu8_epi32( \
        _mm_loadl_epi64((const __m128i *)(const void *)(arr))))
    __m256 tlx = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qlo_x), sx, bx);
    __m256 thx = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qhi_x), sx, bx);
    __m256 tly = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qlo_y), sy, by);
    __m256 thy = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qhi_y), sy, by);
    __m256 tlz = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qlo_z), sz, bz);
    __m256 thz = _mm256_fmadd_ps(TRI_Q8_LOAD(n->qhi_z), sz, bz);
#undef TRI_Q8_LOAD

    __m256 tnear = _mm256_max_ps(
        _mm256_max_ps(_mm256_min_ps(tlx, thx), _mm256_min_ps(tly, thy)),
        _mm256_max_ps(_mm256_min_ps(tlz, thz), tmin8));
    __m256 tfar = _mm256_min_ps(
        _mm256_min_ps(_mm256_max_ps(tlx, thx), _mm256_max_ps(tly, thy)),
        _mm256_min_ps(_mm256_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm256_mul_ps(tfar, _mm256_set1_ps(TRI_SLAB_K));
#endif
    _mm256_store_ps(tnear_out, tnear);
    return _mm256_movemask_ps(_mm256_cmp_ps(tnear, tfar, _CMP_LE_OQ));
}

static int tri_intersect_bvh8q_avx2(const lrt_tri_scene *s, const lrt_ray *ray,
                                    lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_avx_ctx ac;
    tri_avx_setup(&rc, &ac);

    float best_t = ray->tmax;
    float best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                tri_block_isect_avx(&blocks[blk0 + b], &ac, &best_t, &best_u,
                                    &best_v, &best_prim);
            }
            continue;
        }

        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(e.ref)];
        _Alignas(32) float tnear[8];
        int mask = tri_bvh8q_slab_avx(n, &rc, ac.tmin, _mm256_set1_ps(best_t),
                                      tnear);
        mask &= (1 << n->nchildren) - 1;
        uint32_t hit_ref[8];
        float hit_tn[8];
        int nhit = 0;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_bvh8q_avx2(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_avx_ctx ac;
    tri_avx_setup(&rc, &ac);
    __m256 tmax8 = _mm256_set1_ps(ray->tmax);

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
                if (tri_block_occluded_avx(&blocks[blk0 + b], &ac, tmax8)) {
                    return 1;
                }
            }
            continue;
        }
        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(ref)];
        _Alignas(32) float tnear[8];
        int mask = tri_bvh8q_slab_avx(n, &rc, ac.tmin, tmax8, tnear);
        mask &= (1 << n->nchildren) - 1;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, n->child[i], 8);
            stack[sp++] = n->child[i];
        }
    }
    return 0;
}

/* ---- 4-bit / fp8 node variants (AVX2) ----------------------------------- */

/* E4M3 expand of 8 codes (low 8 bytes) to 8 floats (normal + subnormal). */
static inline __m256 tri_e4m3_expand_avx(const uint8_t *bytes) {
    __m256i q = _mm256_cvtepu8_epi32(
        _mm_loadl_epi64((const __m128i *)(const void *)bytes));
    __m256i e = _mm256_and_si256(_mm256_srli_epi32(q, 3), _mm256_set1_epi32(0xF));
    __m256i m = _mm256_and_si256(q, _mm256_set1_epi32(0x7));
    __m256i nb =
        _mm256_or_si256(_mm256_slli_epi32(
                            _mm256_add_epi32(e, _mm256_set1_epi32(120)), 23),
                        _mm256_slli_epi32(m, 20));
    __m256 normal = _mm256_castsi256_ps(nb);
    __m256 sub =
        _mm256_mul_ps(_mm256_cvtepi32_ps(m), _mm256_set1_ps(1.0f / 512.0f));
    __m256 isz =
        _mm256_castsi256_ps(_mm256_cmpeq_epi32(e, _mm256_setzero_si256()));
    return _mm256_blendv_ps(normal, sub, isz);
}
/* Unpack 8 nibbles (child order) from 4 packed bytes to 8 floats. */
static inline __m256 tri_q4_unpack_avx(const uint8_t packed[4]) {
    _Alignas(16) uint8_t n8[8];
    for (int c = 0; c < 8; c++)
        n8[c] = (c & 1) ? (uint8_t)(packed[c >> 1] >> 4)
                        : (uint8_t)(packed[c >> 1] & 0x0F);
    return _mm256_cvtepi32_ps(
        _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(const void *)n8)));
}

static inline int tri_bvh8qf8_slab_avx(const lrt_bvh8q_node *n,
                                       const tri_ray_ctx *rc, __m256 tmin8,
                                       __m256 t_best, float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    return tri_slab8_robust_q(n->org, n->scale, tri_e4m3_expand_avx(n->qlo_x), tri_e4m3_expand_avx(n->qhi_x), tri_e4m3_expand_avx(n->qlo_y), tri_e4m3_expand_avx(n->qhi_y), tri_e4m3_expand_avx(n->qlo_z), tri_e4m3_expand_avx(n->qhi_z), rc, tmin8, t_best, tnear_out);
#endif
    __m256 sx = _mm256_set1_ps(n->scale[0] * rc->invd[0]);
    __m256 sy = _mm256_set1_ps(n->scale[1] * rc->invd[1]);
    __m256 sz = _mm256_set1_ps(n->scale[2] * rc->invd[2]);
    __m256 bx = _mm256_set1_ps((n->org[0] - rc->org[0]) * rc->invd[0]);
    __m256 by = _mm256_set1_ps((n->org[1] - rc->org[1]) * rc->invd[1]);
    __m256 bz = _mm256_set1_ps((n->org[2] - rc->org[2]) * rc->invd[2]);
    __m256 tlx = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qlo_x), sx, bx);
    __m256 thx = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qhi_x), sx, bx);
    __m256 tly = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qlo_y), sy, by);
    __m256 thy = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qhi_y), sy, by);
    __m256 tlz = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qlo_z), sz, bz);
    __m256 thz = _mm256_fmadd_ps(tri_e4m3_expand_avx(n->qhi_z), sz, bz);
    __m256 tnear = _mm256_max_ps(
        _mm256_max_ps(_mm256_min_ps(tlx, thx), _mm256_min_ps(tly, thy)),
        _mm256_max_ps(_mm256_min_ps(tlz, thz), tmin8));
    __m256 tfar = _mm256_min_ps(
        _mm256_min_ps(_mm256_max_ps(tlx, thx), _mm256_max_ps(tly, thy)),
        _mm256_min_ps(_mm256_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm256_mul_ps(tfar, _mm256_set1_ps(TRI_SLAB_K));
#endif
    _mm256_store_ps(tnear_out, tnear);
    return _mm256_movemask_ps(_mm256_cmp_ps(tnear, tfar, _CMP_LE_OQ));
}

static inline int tri_bvh8q4_slab_avx(const lrt_bvh8q4_node *n,
                                      const tri_ray_ctx *rc, __m256 tmin8,
                                      __m256 t_best, float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    return tri_slab8_robust_q(n->org, n->scale, tri_q4_unpack_avx(n->qlo[0]), tri_q4_unpack_avx(n->qhi[0]), tri_q4_unpack_avx(n->qlo[1]), tri_q4_unpack_avx(n->qhi[1]), tri_q4_unpack_avx(n->qlo[2]), tri_q4_unpack_avx(n->qhi[2]), rc, tmin8, t_best, tnear_out);
#endif
    __m256 sx = _mm256_set1_ps(n->scale[0] * rc->invd[0]);
    __m256 sy = _mm256_set1_ps(n->scale[1] * rc->invd[1]);
    __m256 sz = _mm256_set1_ps(n->scale[2] * rc->invd[2]);
    __m256 bx = _mm256_set1_ps((n->org[0] - rc->org[0]) * rc->invd[0]);
    __m256 by = _mm256_set1_ps((n->org[1] - rc->org[1]) * rc->invd[1]);
    __m256 bz = _mm256_set1_ps((n->org[2] - rc->org[2]) * rc->invd[2]);
    __m256 tlx = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qlo[0]), sx, bx);
    __m256 thx = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qhi[0]), sx, bx);
    __m256 tly = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qlo[1]), sy, by);
    __m256 thy = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qhi[1]), sy, by);
    __m256 tlz = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qlo[2]), sz, bz);
    __m256 thz = _mm256_fmadd_ps(tri_q4_unpack_avx(n->qhi[2]), sz, bz);
    __m256 tnear = _mm256_max_ps(
        _mm256_max_ps(_mm256_min_ps(tlx, thx), _mm256_min_ps(tly, thy)),
        _mm256_max_ps(_mm256_min_ps(tlz, thz), tmin8));
    __m256 tfar = _mm256_min_ps(
        _mm256_min_ps(_mm256_max_ps(tlx, thx), _mm256_max_ps(tly, thy)),
        _mm256_min_ps(_mm256_max_ps(tlz, thz), t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm256_mul_ps(tfar, _mm256_set1_ps(TRI_SLAB_K));
#endif
    _mm256_store_ps(tnear_out, tnear);
    return _mm256_movemask_ps(_mm256_cmp_ps(tnear, tfar, _CMP_LE_OQ));
}

/* Generate intersect/occluded AVX2 kernels for an 8-wide quantized node format
 * (identical traversal; only the node type, scene pointer, and slab differ). */
/* Leaf of the quantized-node AVX2 kernels: AVX2 Moller-Trumbore, or under
 * LRT_TRI_WATERTIGHT_TRI the watertight scalar lane test on exact vertices. */
static inline void tri_qleaf_isect(const lrt_tri_scene *s, const lrt_tri8 *blk,
                                   const tri_ray_ctx *rc, const tri_avx_ctx *ac,
                                   float *best_t, float *best_u, float *best_v,
                                   uint32_t *best_prim) {
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->wblk) {
        const float *f = (const float *)(const void *)blk;
        for (int lane = 0; lane < 8; lane++) {
            float t, u, v;
            if (blk->prim_id[lane] == LRT_TRI_NO_HIT) continue;
            if (tri_isect_lane_s(s, f, 8, lane, rc, *best_t, &t, &u, &v)) {
                *best_t = t; *best_u = u; *best_v = v; *best_prim = blk->prim_id[lane];
            }
        }
        return;
    }
#endif
    (void)s; (void)rc;
    tri_block_isect_avx(blk, ac, best_t, best_u, best_v, best_prim);
}
static inline int tri_qleaf_occluded(const lrt_tri_scene *s, const lrt_tri8 *blk,
                                     const tri_ray_ctx *rc, const tri_avx_ctx *ac,
                                     __m256 tmax8) {
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->wblk) {
        const float *f = (const float *)(const void *)blk;
        _Alignas(32) float tm[8];
        _mm256_store_ps(tm, tmax8);
        for (int lane = 0; lane < 8; lane++) {
            float t, u, v;
            if (blk->prim_id[lane] == LRT_TRI_NO_HIT) continue;
            if (tri_isect_lane_s(s, f, 8, lane, rc, tm[0], &t, &u, &v)) return 1;
        }
        return 0;
    }
#endif
    (void)s; (void)rc;
    return tri_block_occluded_avx(blk, ac, tmax8);
}

#define TRI_DEFINE_QNODE_KERNELS(SUF, NODET, NODES, SLAB)                      \
    static int tri_intersect_##SUF##_avx2(const lrt_tri_scene *s,             \
                                          const lrt_ray *ray, lrt_hit *hit) {  \
        tri_ray_ctx rc;                                                        \
        tri_ray_setup(ray, &rc);                                              \
        tri_avx_ctx ac;                                                        \
        tri_avx_setup(&rc, &ac);                                              \
        float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;               \
        uint32_t best_prim = LRT_TRI_NO_HIT;                                   \
        tri_stack_entry stack[TRI_STACK_SIZE];                                \
        int sp = 0;                                                            \
        stack[sp].ref = s->root;                                              \
        stack[sp].tnear = rc.tmin;                                            \
        sp++;                                                                  \
        while (sp > 0) {                                                       \
            tri_stack_entry e = stack[--sp];                                  \
            if (e.tnear >= best_t) continue;                                  \
            if (TRI_REF_IS_LEAF(e.ref)) {                                     \
                uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref); \
                const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;         \
                for (uint32_t b = 0; b < nblk; b++)                          \
                    tri_qleaf_isect(s, &blocks[blk0 + b], &rc, &ac, &best_t,  \
                                    &best_u, &best_v, &best_prim);            \
                continue;                                                     \
            }                                                                 \
            const NODET *n = &s->NODES[TRI_REF_NODE(e.ref)];                  \
            _Alignas(32) float tnear[8];                                      \
            int mask = SLAB(n, &rc, ac.tmin, _mm256_set1_ps(best_t), tnear);  \
            mask &= (1 << n->nchildren) - 1;                                  \
            uint32_t hit_ref[8];                                              \
            float hit_tn[8];                                                  \
            int nhit = 0;                                                      \
            while (mask) {                                                     \
                int i = lrt_ctz((unsigned)mask);                        \
                mask &= mask - 1;                                             \
                tri_prefetch_ref(s, n->child[i], 8);                         \
                int j = nhit++;                                              \
                while (j > 0 && hit_tn[j - 1] > tnear[i]) {                   \
                    hit_tn[j] = hit_tn[j - 1];                               \
                    hit_ref[j] = hit_ref[j - 1];                             \
                    j--;                                                     \
                }                                                             \
                hit_tn[j] = tnear[i];                                        \
                hit_ref[j] = n->child[i];                                    \
            }                                                                 \
            for (int i = nhit - 1; i >= 0; i--) {                            \
                stack[sp].ref = hit_ref[i];                                  \
                stack[sp].tnear = hit_tn[i];                                 \
                sp++;                                                        \
            }                                                                 \
        }                                                                     \
        if (hit) {                                                            \
            hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;            \
            hit->u = best_u;                                                  \
            hit->v = best_v;                                                  \
            hit->prim_id = best_prim;                                        \
        }                                                                     \
        return best_prim != LRT_TRI_NO_HIT;                                  \
    }                                                                         \
    static int tri_occluded_##SUF##_avx2(const lrt_tri_scene *s,             \
                                         const lrt_ray *ray) {                \
        tri_ray_ctx rc;                                                        \
        tri_ray_setup(ray, &rc);                                              \
        tri_avx_ctx ac;                                                        \
        tri_avx_setup(&rc, &ac);                                              \
        __m256 tmax8 = _mm256_set1_ps(ray->tmax);                            \
        uint32_t stack[TRI_STACK_SIZE];                                       \
        int sp = 0;                                                            \
        stack[sp++] = s->root;                                                \
        while (sp > 0) {                                                       \
            uint32_t ref = stack[--sp];                                       \
            if (TRI_REF_IS_LEAF(ref)) {                                       \
                uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref); \
                const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;         \
                for (uint32_t b = 0; b < nblk; b++)                          \
                    if (tri_qleaf_occluded(s, &blocks[blk0 + b], &rc, &ac, tmax8)) \
                        return 1;                                            \
                continue;                                                     \
            }                                                                 \
            const NODET *n = &s->NODES[TRI_REF_NODE(ref)];                    \
            _Alignas(32) float tnear[8];                                      \
            int mask = SLAB(n, &rc, ac.tmin, tmax8, tnear);                  \
            mask &= (1 << n->nchildren) - 1;                                  \
            while (mask) {                                                     \
                int i = lrt_ctz((unsigned)mask);                        \
                mask &= mask - 1;                                             \
                tri_prefetch_ref(s, n->child[i], 8);                         \
                if (sp < TRI_STACK_SIZE) stack[sp++] = n->child[i];          \
            }                                                                 \
        }                                                                     \
        return 0;                                                             \
    }

TRI_DEFINE_QNODE_KERNELS(bvh8qf8, lrt_bvh8q_node, nodes8q, tri_bvh8qf8_slab_avx)
TRI_DEFINE_QNODE_KERNELS(bvh8q4, lrt_bvh8q4_node, nodes8q4, tri_bvh8q4_slab_avx)

/* ---- Software-pipelined batch traversal (BVH8/BVH8Q, AVX2) ----------------
 * Same scheme as the BVH4 pipeline; one state serves both 8-wide node
 * encodings (the per-step branch on s->quantized is loop-invariant and
 * predicted perfectly). The 8-wide nodes are 2-4x larger than BVH4's, so a
 * narrower pipe keeps the in-flight footprint from thrashing the shared
 * cache when many threads run. */
#ifndef TRI_PIPE_WIDTH8
#define TRI_PIPE_WIDTH8 TRI_PIPE_WIDTH
#endif
typedef struct tri_pipe8_state {
    tri_ray_ctx rc;
    tri_avx_ctx ac;
    float best_t, best_u, best_v;
    uint32_t best_prim;
    lrt_hit *hit;
    int sp;
    tri_stack_entry stack[TRI_STACK_SIZE];
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop8_ctx wc;
    int wc_ready;
#endif
} tri_pipe8_state;

static inline void tri_pipe8_init(const lrt_tri_scene *s, tri_pipe8_state *st,
                                  const lrt_ray *ray, lrt_hit *hit) {
    tri_ray_setup(ray, &st->rc);
    tri_avx_setup(&st->rc, &st->ac);
#ifdef LRT_TRI_WATERTIGHT_TRI
    st->wc_ready = 0; /* lazy: set up at the first leaf */
#endif
    st->best_t = ray->tmax;
    st->best_u = 0.0f;
    st->best_v = 0.0f;
    st->best_prim = LRT_TRI_NO_HIT;
    st->hit = hit;
    st->stack[0].ref = s->root;
    st->stack[0].tnear = st->rc.tmin;
    st->sp = 1;
}

static inline int tri_pipe8_step(const lrt_tri_scene *s, tri_pipe8_state *st) {
    while (st->sp > 0) {
        tri_stack_entry e = st->stack[--st->sp];
        if (e.tnear >= st->best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    if (!st->wc_ready) {
                        tri_woop8_setup(&st->rc, &st->wc);
                        st->wc_ready = 1;
                    }
                    tri_woop8_block(s->wblk + (size_t)(blk0 + b) * 80, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 80 + 72),
                                    &st->wc, &st->best_t, &st->best_u, &st->best_v, &st->best_prim);
                    continue;
                }
#endif
                tri_block_isect_avx(&blocks[blk0 + b], &st->ac, &st->best_t,
                                    &st->best_u, &st->best_v, &st->best_prim);
            }
            return 1;
        }

        _Alignas(32) float tnear[8];
        const uint32_t *child;
        int mask;
        if (s->quantized) {
            const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(e.ref)];
            mask = tri_bvh8q_slab_avx(n, &st->rc, st->ac.tmin,
                                      _mm256_set1_ps(st->best_t), tnear);
            mask &= (1 << n->nchildren) - 1;
            child = n->child;
        } else {
            const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(e.ref)];
            mask = tri_bvh8_slab_avx(n, &st->ac, _mm256_set1_ps(st->best_t),
                                     tnear);
            mask &= (1 << n->nchildren) - 1;
            child = n->child;
        }
        uint32_t hit_ref[8];
        float hit_tn[8];
        int nhit = 0;
        while (mask) {
            int i = lrt_ctz((unsigned)mask);
            mask &= mask - 1;
            tri_prefetch_ref(s, child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            st->stack[st->sp].ref = hit_ref[i];
            st->stack[st->sp].tnear = hit_tn[i];
            st->sp++;
        }
        return 1;
    }
    return 0;
}

static inline void tri_pipe8_finish(tri_pipe8_state *st) {
    st->hit->t = st->best_prim != LRT_TRI_NO_HIT ? st->best_t : 0.0f;
    st->hit->u = st->best_u;
    st->hit->v = st->best_v;
    st->hit->prim_id = st->best_prim;
}

static void tri_intersect1N_bvh8_avx2(const lrt_tri_scene *s,
                                      const lrt_ray *rays, lrt_hit *hits,
                                      size_t n) {
    if (n < TRI_PIPE_WIDTH8 * 2u) {
        for (size_t i = 0; i < n; i++) {
            if (s->quantized) {
                tri_intersect_bvh8q_avx2(s, &rays[i], &hits[i]);
            } else {
                tri_intersect_bvh8_avx2(s, &rays[i], &hits[i]);
            }
        }
        return;
    }
    tri_pipe8_state st[TRI_PIPE_WIDTH8];
    size_t next = 0;
    unsigned alive = 0;
    for (int k = 0; k < TRI_PIPE_WIDTH8; k++) {
        tri_pipe8_init(s, &st[k], &rays[next], &hits[next]);
        next++;
        alive |= 1u << k;
    }
    while (alive) {
        for (int k = 0; k < TRI_PIPE_WIDTH8; k++) {
            if (!(alive & (1u << k))) continue;
            if (!tri_pipe8_step(s, &st[k])) {
                tri_pipe8_finish(&st[k]);
                if (next < n) {
                    tri_pipe8_init(s, &st[k], &rays[next], &hits[next]);
                    next++;
                } else {
                    alive &= ~(1u << k);
                }
            }
        }
    }
}

/* Pipelined any-hit for the 8-wide layouts. */
typedef struct tri_pipeocc8_state {
    tri_ray_ctx rc;
    tri_avx_ctx ac;
    __m256 tmax8;
    uint8_t *out;
    int sp;
    uint32_t stack[TRI_STACK_SIZE];
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop8_ctx wc;
    int wc_ready;
#endif
} tri_pipeocc8_state;

static inline void tri_pipeocc8_init(const lrt_tri_scene *s,
                                     tri_pipeocc8_state *st,
                                     const lrt_ray *ray, uint8_t *out) {
    tri_ray_setup(ray, &st->rc);
    tri_avx_setup(&st->rc, &st->ac);
#ifdef LRT_TRI_WATERTIGHT_TRI
    st->wc_ready = 0; /* lazy: set up at the first leaf */
#endif
    st->tmax8 = _mm256_set1_ps(ray->tmax);
    st->out = out;
    st->stack[0] = s->root;
    st->sp = 1;
}

static inline int tri_pipeocc8_step(const lrt_tri_scene *s,
                                    tri_pipeocc8_state *st) {
    if (st->sp <= 0) {
        *st->out = 0;
        return 0;
    }
    uint32_t ref = st->stack[--st->sp];
    if (TRI_REF_IS_LEAF(ref)) {
        uint32_t blk0 = TRI_REF_BLOCK(ref);
        uint32_t nblk = TRI_REF_NBLOCKS(ref);
        const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
        for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
            if (s->wblk) {
                if (!st->wc_ready) {
                    tri_woop8_setup(&st->rc, &st->wc);
                    st->wc_ready = 1;
                }
                if (tri_woop8_block_occ(s->wblk + (size_t)(blk0 + b) * 80, (const uint32_t *)(s->wblk + (size_t)(blk0 + b) * 80 + 72), &st->wc,
                                        _mm256_cvtss_f32(st->tmax8))) {
                    *st->out = 1;
                    return 0;
                }
                continue;
            }
#endif
            if (tri_block_occluded_avx(&blocks[blk0 + b], &st->ac, st->tmax8)) {
                *st->out = 1;
                return 0;
            }
        }
        return 1;
    }
    _Alignas(32) float tnear[8];
    const uint32_t *child;
    int mask;
    if (s->quantized) {
        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(ref)];
        mask = tri_bvh8q_slab_avx(n, &st->rc, st->ac.tmin, st->tmax8, tnear);
        mask &= (1 << n->nchildren) - 1;
        child = n->child;
    } else {
        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(ref)];
        mask = tri_bvh8_slab_avx(n, &st->ac, st->tmax8, tnear);
        mask &= (1 << n->nchildren) - 1;
        child = n->child;
    }
    while (mask) {
        int i = lrt_ctz((unsigned)mask);
        mask &= mask - 1;
        tri_prefetch_ref(s, child[i], 8);
        st->stack[st->sp++] = child[i];
    }
    return 1;
}

static void tri_occluded1N_bvh8_avx2(const lrt_tri_scene *s,
                                     const lrt_ray *rays, uint8_t *occluded,
                                     size_t n) {
    if (n < TRI_PIPE_WIDTH8 * 2u) {
        for (size_t i = 0; i < n; i++) {
            occluded[i] = (uint8_t)(s->quantized
                                        ? tri_occluded_bvh8q_avx2(s, &rays[i])
                                        : tri_occluded_bvh8_avx2(s, &rays[i]));
        }
        return;
    }
    tri_pipeocc8_state st[TRI_PIPE_WIDTH8];
    size_t next = 0;
    unsigned alive = 0;
    for (int k = 0; k < TRI_PIPE_WIDTH8; k++) {
        tri_pipeocc8_init(s, &st[k], &rays[next], &occluded[next]);
        next++;
        alive |= 1u << k;
    }
    while (alive) {
        for (int k = 0; k < TRI_PIPE_WIDTH8; k++) {
            if (!(alive & (1u << k))) continue;
            if (!tri_pipeocc8_step(s, &st[k])) {
                if (next < n) {
                    tri_pipeocc8_init(s, &st[k], &rays[next], &occluded[next]);
                    next++;
                } else {
                    alive &= ~(1u << k);
                }
            }
        }
    }
}

#endif /* LRT_TRI_HAS_AVX2 */

/* Generic per-layout node view + decode (full definition below); forward
 * declared here so the SVE ray packet can walk any layout. */
typedef struct tri_node_view {
    const float *lo_x, *lo_y, *lo_z, *hi_x, *hi_y, *hi_z;
    const uint32_t *child;
    int n;
} tri_node_view;
static inline void tri_node_load(const lrt_tri_scene *s, uint32_t node_ref,
                                 float *dec, tri_node_view *v);

/* ========================================================================= */
/* ARM SVE BVH8 (A64FX = 512-bit). A mirror of the AVX2 BVH8 path. Each      */
/* node/leaf uses the low 8 of 16 fp32 lanes (svwhilelt_b32(0,8)); on A64FX  */
/* a predicated-off lane is free per-instruction, so 8-of-16 costs the same  */
/* as a hypothetical narrow vector while keeping the existing BVH8 layout.   */
/* SVE sizeless vector types can't be struct members, so the ray context is  */
/* broadcast (svdup) inside each call rather than cached in a struct. The     */
/* slab uses (bound-org)*invd to match tri_slab_scalar; the hit list is       */
/* materialized to float[8] and the existing scalar insertion-sort drives the */
/* nearest-first push, byte-for-byte reproducing the AVX2 traversal order.   */
/* ========================================================================= */
#if LRT_TRI_HAS_SVE

#define TRI_SVE_P8() svwhilelt_b32((uint32_t)0, (uint32_t)8)
/* Leaf multiply-adds: fused by default; separate mul + add under
 * LRT_TRI_BITEXACT (same left-associated order as tri_isect_lane). */
#ifdef LRT_TRI_BITEXACT
#define TRI_SVMLA(pg, acc, a, b) svadd_f32_x(pg, acc, svmul_f32_x(pg, a, b))
#define TRI_SVMLS(pg, acc, a, b) svsub_f32_x(pg, acc, svmul_f32_x(pg, a, b))
#else
#define TRI_SVMLA(pg, acc, a, b) svmla_f32_x(pg, acc, a, b)
#define TRI_SVMLS(pg, acc, a, b) svmls_f32_x(pg, acc, a, b)
#endif
/* Slab min/max: native svmin/svmax (NaN-propagating) by default; under
 * LRT_TRI_SLAB_ROBUST the x86 semantics `a < b ? a : b` (svsel) with the
 * NaN-dropping operand order of tri_slab_scalar, and sinv for d == 0. */
#ifdef LRT_TRI_SLAB_ROBUST
#define TRI_SVMIN(pg, a, b) svsel_f32(svcmplt_f32(pg, a, b), a, b)
#define TRI_SVMAX(pg, a, b) svsel_f32(svcmpgt_f32(pg, a, b), a, b)
#define TRI_SVTN(pg, tl, th) TRI_SVMIN(pg, th, tl)
#define TRI_SINV(rc, k) ((rc)->sinv[k])
#else
#define TRI_SVMIN(pg, a, b) svmin_f32_x(pg, a, b)
#define TRI_SVMAX(pg, a, b) svmax_f32_x(pg, a, b)
#define TRI_SVTN(pg, tl, th) svmin_f32_x(pg, tl, th)
#define TRI_SINV(rc, k) ((rc)->invd[k])
#endif

/* Relative parallel-det cull (8 lanes), mirror of tri_isect_det_parallel8. */
static inline svbool_t tri_det_parallel_sve(svbool_t pg, svfloat32_t e1x,
                                            svfloat32_t e1y, svfloat32_t e1z,
                                            svfloat32_t e2x, svfloat32_t e2y,
                                            svfloat32_t e2z, svfloat32_t det) {
    svfloat32_t e1l2 = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e1x, e1x),
                                                    e1y, e1y),
                                   e1z, e1z);
    svfloat32_t e2l2 = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e2x, e2x),
                                                    e2y, e2y),
                                   e2z, e2z);
    svfloat32_t zero = svdup_f32(0.0f);
    svfloat32_t scale = svadd_f32_x(pg, svsqrt_f32_x(pg, svmax_f32_x(pg, e1l2, zero)),
                                    svsqrt_f32_x(pg, svmax_f32_x(pg, e2l2, zero)));
#ifdef LRT_TRI_BITEXACT /* scalar order/predicate, as tri_isect_det_parallel */
    svfloat32_t rel = svmul_f32_x(pg, svmul_f32_x(pg, svdup_f32(TRI_ISECT_DET_EPS_SCALE), scale), scale);
    rel = svsel_f32(svcmplt_f32(pg, rel, svdup_f32(TRI_ISECT_DET_EPS_MIN)), svdup_f32(TRI_ISECT_DET_EPS_MIN), rel);
    rel = svsel_f32(svcmpgt_f32(pg, rel, svdup_f32(TRI_ISECT_DET_EPS_MAX)), svdup_f32(TRI_ISECT_DET_EPS_MAX), rel);
    svbool_t par = svand_b_z(pg, svcmpgt_f32(pg, det, svneg_f32_x(pg, rel)), svcmplt_f32(pg, det, rel));
    return svnot_b_z(pg, par);
#else
    svfloat32_t rel = svmul_f32_x(pg, svdup_f32(TRI_ISECT_DET_EPS_SCALE),
                                  svmul_f32_x(pg, scale, scale));
    rel = svmax_f32_x(pg, svdup_f32(TRI_ISECT_DET_EPS_MIN), rel);
    rel = svmin_f32_x(pg, svdup_f32(TRI_ISECT_DET_EPS_MAX), rel);
    return svcmpgt_f32(pg, svabs_f32_x(pg, det), rel);
#endif
}

/* Watertight SVE leaf: the fp32 Woop test on the exact-vertex SoA block
 * (`wblk`, 10*w floats: v0 xyz, v1 xyz, v2 xyz, ids). The ray's dominant
 * axis, shear and scale are scalar (uniform); the edge functions are
 * lane-parallel with separate mul/sub (no FMA), mirroring tri_woop8_lanes and
 * tri_woop_one so every lane is bit-identical to the scalar test. One kernel
 * serves width 8 (BVH8) and 16 (BVH16). */
typedef struct tri_woop_sve_ctx {
    int kx, ky, kz;
    float sx, sy, sz, ox, oy, oz, tmin;
} tri_woop_sve_ctx;

static inline void tri_woop_sve_setup(const tri_ray_ctx *rc,
                                      tri_woop_sve_ctx *w) {
    const float *d = rc->dir, *o = rc->org;
    float a0 = copysignf(d[0], 1.0f), a1 = copysignf(d[1], 1.0f),
          a2 = copysignf(d[2], 1.0f);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    int kx = kz + 1;
    if (kx == 3) kx = 0;
    int ky = kx + 1;
    if (ky == 3) ky = 0;
    if (d[kz] < 0.0f) {
        int t = kx;
        kx = ky;
        ky = t;
    }
    w->kx = kx; w->ky = ky; w->kz = kz;
    w->sx = d[kx] / d[kz];
    w->sy = d[ky] / d[kz];
    w->sz = 1.0f / d[kz];
    w->ox = o[kx]; w->oy = o[ky]; w->oz = o[kz];
    w->tmin = rc->tmin;
}

/* Materialise t/u/v/det for the lanes passing the edge-sign, det, and
 * [tmin, best) tests; T is +INF elsewhere. Returns whether any lane passed. */
static inline int tri_woop_sve_core(const float *wb, int w,
                                    const tri_woop_sve_ctx *c, float best,
                                    float T[16], float U[16], float V[16],
                                    float D[16]) {
    svbool_t pg = svwhilelt_b32((uint32_t)0, (uint32_t)w);
    svfloat32_t ox = svdup_f32(c->ox), oy = svdup_f32(c->oy), oz = svdup_f32(c->oz);
    svfloat32_t sx = svdup_f32(c->sx), sy = svdup_f32(c->sy), sz = svdup_f32(c->sz);
    svfloat32_t ax = svsub_f32_x(pg, svld1_f32(pg, wb + (0 + c->kx) * w), ox);
    svfloat32_t ay = svsub_f32_x(pg, svld1_f32(pg, wb + (0 + c->ky) * w), oy);
    svfloat32_t az = svsub_f32_x(pg, svld1_f32(pg, wb + (0 + c->kz) * w), oz);
    svfloat32_t bx = svsub_f32_x(pg, svld1_f32(pg, wb + (3 + c->kx) * w), ox);
    svfloat32_t by = svsub_f32_x(pg, svld1_f32(pg, wb + (3 + c->ky) * w), oy);
    svfloat32_t bz = svsub_f32_x(pg, svld1_f32(pg, wb + (3 + c->kz) * w), oz);
    svfloat32_t cx = svsub_f32_x(pg, svld1_f32(pg, wb + (6 + c->kx) * w), ox);
    svfloat32_t cy = svsub_f32_x(pg, svld1_f32(pg, wb + (6 + c->ky) * w), oy);
    svfloat32_t cz = svsub_f32_x(pg, svld1_f32(pg, wb + (6 + c->kz) * w), oz);
    ax = svsub_f32_x(pg, ax, svmul_f32_x(pg, sx, az));
    ay = svsub_f32_x(pg, ay, svmul_f32_x(pg, sy, az));
    bx = svsub_f32_x(pg, bx, svmul_f32_x(pg, sx, bz));
    by = svsub_f32_x(pg, by, svmul_f32_x(pg, sy, bz));
    cx = svsub_f32_x(pg, cx, svmul_f32_x(pg, sx, cz));
    cy = svsub_f32_x(pg, cy, svmul_f32_x(pg, sy, cz));
    svfloat32_t ue = svsub_f32_x(pg, svmul_f32_x(pg, cx, by), svmul_f32_x(pg, cy, bx));
    svfloat32_t ve = svsub_f32_x(pg, svmul_f32_x(pg, ax, cy), svmul_f32_x(pg, ay, cx));
    svfloat32_t we = svsub_f32_x(pg, svmul_f32_x(pg, bx, ay), svmul_f32_x(pg, by, ax));
    svfloat32_t z = svdup_f32(0.0f);
    svbool_t neg = svorr_b_z(pg, svorr_b_z(pg, svcmplt_f32(pg, ue, z),
                                           svcmplt_f32(pg, ve, z)),
                             svcmplt_f32(pg, we, z));
    svbool_t pos = svorr_b_z(pg, svorr_b_z(pg, svcmpgt_f32(pg, ue, z),
                                           svcmpgt_f32(pg, ve, z)),
                             svcmpgt_f32(pg, we, z));
    svfloat32_t det = svadd_f32_x(pg, svadd_f32_x(pg, ue, ve), we);
    svbool_t ok = svbic_b_z(pg, svcmpne_f32(pg, det, z), svand_b_z(pg, neg, pos));
    svfloat32_t num = svadd_f32_x(
        pg, svadd_f32_x(pg, svmul_f32_x(pg, ue, svmul_f32_x(pg, sz, az)),
                        svmul_f32_x(pg, ve, svmul_f32_x(pg, sz, bz))),
        svmul_f32_x(pg, we, svmul_f32_x(pg, sz, cz)));
    svfloat32_t tt = svdiv_f32_x(pg, num, det);
    ok = svand_b_z(pg, ok,
                   svand_b_z(pg, svcmpge_f32(pg, tt, svdup_f32(c->tmin)),
                             svcmplt_f32(pg, tt, svdup_f32(best))));
    svst1_f32(pg, T, svsel_f32(ok, tt, svdup_f32(TRI_INF_F)));
    svst1_f32(pg, U, ve);
    svst1_f32(pg, V, we);
    svst1_f32(pg, D, det);
    return svptest_any(pg, ok);
}

/* Closest hit in one block (mirrors tri_woop8_block). */
static inline void tri_woop_sve_block(const float *wb, const uint32_t *ids,
                                      int w, const tri_woop_sve_ctx *c,
                                      float *best_t, float *best_u,
                                      float *best_v, uint32_t *best_prim) {
    _Alignas(64) float T[16], U[16], V[16], D[16];
    if (!tri_woop_sve_core(wb, w, c, *best_t, T, U, V, D)) return;
    int bl = -1;
    float bt = *best_t;
    for (int l = 0; l < w; l++)
        if (ids[l] != LRT_TRI_NO_HIT && T[l] < bt) {
            bt = T[l];
            bl = l;
        }
    if (bl < 0) return;
    *best_t = bt;
    *best_u = U[bl] / D[bl];
    *best_v = V[bl] / D[bl];
    *best_prim = ids[bl];
}

/* Any hit in one block (mirrors tri_woop8_block_occ: half-open t < tmax). */
static inline int tri_woop_sve_occ(const float *wb, const uint32_t *ids, int w,
                                   const tri_woop_sve_ctx *c, float tmax) {
    _Alignas(64) float T[16], U[16], V[16], D[16];
    if (!tri_woop_sve_core(wb, w, c, tmax, T, U, V, D)) return 0;
    for (int l = 0; l < w; l++)
        if (ids[l] != LRT_TRI_NO_HIT && T[l] < tmax) return 1;
    return 0;
}

/* 8-wide SoA Moller-Trumbore over one lrt_tri8 block. Updates best in place. */
static inline void tri_block_isect_sve(const lrt_tri8 *blk,
                                       const tri_ray_ctx *rc, float *best_t,
                                       float *best_u, float *best_v,
                                       uint32_t *best_prim) {
    svbool_t pg = TRI_SVE_P8();
    svfloat32_t dirx = svdup_f32(rc->dir[0]), diry = svdup_f32(rc->dir[1]),
                dirz = svdup_f32(rc->dir[2]);
    svfloat32_t e1x = svld1_f32(pg, blk->e1x), e1y = svld1_f32(pg, blk->e1y),
                e1z = svld1_f32(pg, blk->e1z);
    svfloat32_t e2x = svld1_f32(pg, blk->e2x), e2y = svld1_f32(pg, blk->e2y),
                e2z = svld1_f32(pg, blk->e2z);
    svfloat32_t px = TRI_SVMLS(pg, svmul_f32_x(pg, diry, e2z), dirz, e2y);
    svfloat32_t py = TRI_SVMLS(pg, svmul_f32_x(pg, dirz, e2x), dirx, e2z);
    svfloat32_t pz = TRI_SVMLS(pg, svmul_f32_x(pg, dirx, e2y), diry, e2x);
    svfloat32_t det = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e1x, px),
                                                  e1y, py),
                                  e1z, pz);
    svbool_t valid = tri_det_parallel_sve(pg, e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!svptest_any(pg, valid)) return;

    svfloat32_t inv_det = svdiv_f32_x(pg, svdup_f32(1.0f), det);
    svfloat32_t tvx = svsub_f32_x(pg, svdup_f32(rc->org[0]), svld1_f32(pg, blk->v0x));
    svfloat32_t tvy = svsub_f32_x(pg, svdup_f32(rc->org[1]), svld1_f32(pg, blk->v0y));
    svfloat32_t tvz = svsub_f32_x(pg, svdup_f32(rc->org[2]), svld1_f32(pg, blk->v0z));
    svfloat32_t u = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, tvx, px), tvy, py),
                        tvz, pz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, u, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid, svcmple_f32(pg, u, svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return;

    svfloat32_t qx = TRI_SVMLS(pg, svmul_f32_x(pg, tvy, e1z), tvz, e1y);
    svfloat32_t qy = TRI_SVMLS(pg, svmul_f32_x(pg, tvz, e1x), tvx, e1z);
    svfloat32_t qz = TRI_SVMLS(pg, svmul_f32_x(pg, tvx, e1y), tvy, e1x);
    svfloat32_t v = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, dirx, qx), diry, qy),
                        dirz, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, v, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid,
                      svcmple_f32(pg, svadd_f32_x(pg, u, v), svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return;

    svfloat32_t t = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e2x, qx), e2y, qy),
                        e2z, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, t, svdup_f32(rc->tmin)));
    valid = svand_b_z(pg, valid, svcmplt_f32(pg, t, svdup_f32(*best_t)));
    if (!svptest_any(pg, valid)) return;

    /* Materialize: invalid lanes get +INF so the scalar winner loop skips
     * them (no movemask needed). */
    _Alignas(64) float ta[8], ua[8], va[8];
    svst1_f32(pg, ta, svsel_f32(valid, t, svdup_f32(TRI_INF_F)));
    svst1_f32(pg, ua, u);
    svst1_f32(pg, va, v);
    for (int lane = 0; lane < 8; lane++) {
        if (ta[lane] < *best_t) {
            *best_t = ta[lane];
            *best_u = ua[lane];
            *best_v = va[lane];
            *best_prim = blk->prim_id[lane];
        }
    }
}

static inline int tri_block_occluded_sve(const lrt_tri8 *blk,
                                         const tri_ray_ctx *rc, float tmax) {
    svbool_t pg = TRI_SVE_P8();
    svfloat32_t dirx = svdup_f32(rc->dir[0]), diry = svdup_f32(rc->dir[1]),
                dirz = svdup_f32(rc->dir[2]);
    svfloat32_t e1x = svld1_f32(pg, blk->e1x), e1y = svld1_f32(pg, blk->e1y),
                e1z = svld1_f32(pg, blk->e1z);
    svfloat32_t e2x = svld1_f32(pg, blk->e2x), e2y = svld1_f32(pg, blk->e2y),
                e2z = svld1_f32(pg, blk->e2z);
    svfloat32_t px = TRI_SVMLS(pg, svmul_f32_x(pg, diry, e2z), dirz, e2y);
    svfloat32_t py = TRI_SVMLS(pg, svmul_f32_x(pg, dirz, e2x), dirx, e2z);
    svfloat32_t pz = TRI_SVMLS(pg, svmul_f32_x(pg, dirx, e2y), diry, e2x);
    svfloat32_t det = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e1x, px),
                                                  e1y, py),
                                  e1z, pz);
    svbool_t valid = tri_det_parallel_sve(pg, e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t inv_det = svdiv_f32_x(pg, svdup_f32(1.0f), det);
    svfloat32_t tvx = svsub_f32_x(pg, svdup_f32(rc->org[0]), svld1_f32(pg, blk->v0x));
    svfloat32_t tvy = svsub_f32_x(pg, svdup_f32(rc->org[1]), svld1_f32(pg, blk->v0y));
    svfloat32_t tvz = svsub_f32_x(pg, svdup_f32(rc->org[2]), svld1_f32(pg, blk->v0z));
    svfloat32_t u = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, tvx, px), tvy, py),
                        tvz, pz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, u, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid, svcmple_f32(pg, u, svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t qx = TRI_SVMLS(pg, svmul_f32_x(pg, tvy, e1z), tvz, e1y);
    svfloat32_t qy = TRI_SVMLS(pg, svmul_f32_x(pg, tvz, e1x), tvx, e1z);
    svfloat32_t qz = TRI_SVMLS(pg, svmul_f32_x(pg, tvx, e1y), tvy, e1x);
    svfloat32_t v = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, dirx, qx), diry, qy),
                        dirz, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, v, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid,
                      svcmple_f32(pg, svadd_f32_x(pg, u, v), svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t t = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e2x, qx), e2y, qy),
                        e2z, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, t, svdup_f32(rc->tmin)));
    valid = svand_b_z(pg, valid, svcmplt_f32(pg, t, svdup_f32(tmax))); /* half-open, as scalar */
    return svptest_any(pg, valid);
}

/* One ray vs the 8 child boxes; writes per-slot tnear and tfar to float[8]. */
static inline void tri_bvh8_slab_sve(const lrt_bvh8_node *n,
                                     const tri_ray_ctx *rc, float best_t,
                                     float *tnear_out, float *tfar_out) {
    svbool_t pg = TRI_SVE_P8();
    svfloat32_t orgx = svdup_f32(rc->org[0]), orgy = svdup_f32(rc->org[1]),
                orgz = svdup_f32(rc->org[2]);
    svfloat32_t invdx = svdup_f32(TRI_SINV(rc, 0)), invdy = svdup_f32(TRI_SINV(rc, 1)),
                invdz = svdup_f32(TRI_SINV(rc, 2));
    svfloat32_t tlx = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_x), orgx), invdx);
    svfloat32_t thx = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_x), orgx), invdx);
    svfloat32_t tly = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_y), orgy), invdy);
    svfloat32_t thy = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_y), orgy), invdy);
    svfloat32_t tlz = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_z), orgz), invdz);
    svfloat32_t thz = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_z), orgz), invdz);
    svfloat32_t tnear = TRI_SVMAX(
        pg, TRI_SVMAX(pg, TRI_SVTN(pg, tlx, thx), TRI_SVTN(pg, tly, thy)),
        TRI_SVMAX(pg, TRI_SVTN(pg, tlz, thz), svdup_f32(rc->tmin)));
    svfloat32_t tfar = TRI_SVMIN(
        pg, TRI_SVMIN(pg, TRI_SVMAX(pg, tlx, thx), TRI_SVMAX(pg, tly, thy)),
        TRI_SVMIN(pg, TRI_SVMAX(pg, tlz, thz), svdup_f32(best_t)));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = svmul_n_f32_x(pg, tfar, TRI_SLAB_K);
#endif
    svst1_f32(pg, tnear_out, tnear);
    svst1_f32(pg, tfar_out, tfar);
}

static int tri_intersect_bvh8_sve(const lrt_tri_scene *s, const lrt_ray *ray,
                                  lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop_sve_ctx wc;
    if (s->wblk) tri_woop_sve_setup(&rc, &wc);
#endif

    float best_t = ray->tmax;
    float best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref);
            uint32_t nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    const float *wb = s->wblk + (size_t)(blk0 + b) * 80;
                    tri_woop_sve_block(wb, (const uint32_t *)(wb + 72), 8, &wc,
                                       &best_t, &best_u, &best_v, &best_prim);
                    continue;
                }
#endif
                tri_block_isect_sve(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                    &best_v, &best_prim);
            }
            continue;
        }

        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(e.ref)];
        _Alignas(64) float tnear[8], tfar[8];
        tri_bvh8_slab_sve(n, &rc, TRI_CULL_T(best_t, ray->tmax), tnear, tfar);
        int nch = (int)n->nchildren;
#ifdef LRT_TRI_EXACT_NEAREST
        for (int k = 0; k < nch; k++)
            if (tnear[k] <= tfar[k]) tnear[k] = rc.tmin; /* keep hit test, push tmin */
#endif
        uint32_t hit_ref[8];
        float hit_tn[8];
        int nhit = 0;
        for (int i = 0; i < nch; i++) {
            if (!(tnear[i] <= tfar[i])) continue;
            tri_prefetch_ref(s, n->child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_bvh8_sve(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    float tmax = ray->tmax;
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop_sve_ctx wc;
    if (s->wblk) tri_woop_sve_setup(&rc, &wc);
#endif

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;

    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref);
            uint32_t nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    const float *wb = s->wblk + (size_t)(blk0 + b) * 80;
                    if (tri_woop_sve_occ(wb, (const uint32_t *)(wb + 72), 8, &wc, tmax))
                        return 1;
                    continue;
                }
#endif
                if (tri_block_occluded_sve(&blocks[blk0 + b], &rc, tmax)) return 1;
            }
            continue;
        }
        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(ref)];
        _Alignas(64) float tnear[8], tfar[8];
        tri_bvh8_slab_sve(n, &rc, tmax, tnear, tfar);
        int nch = (int)n->nchildren;
        for (int i = 0; i < nch; i++) {
            if (tnear[i] <= tfar[i]) {
                tri_prefetch_ref(s, n->child[i], 8);
                stack[sp++] = n->child[i];
            }
        }
    }
    return 0;
}

/* ===== SVE BVH16: 16-wide node + leaf, filling all 16 A64FX fp32 lanes ===== */

/* 16-wide Moller-Trumbore over one lrt_tri16 block (full svptrue_b32). */
static inline void tri_block_isect_sve16(const lrt_tri16 *blk,
                                         const tri_ray_ctx *rc, float *best_t,
                                         float *best_u, float *best_v,
                                         uint32_t *best_prim) {
    svbool_t pg = svptrue_b32();
    svfloat32_t dirx = svdup_f32(rc->dir[0]), diry = svdup_f32(rc->dir[1]),
                dirz = svdup_f32(rc->dir[2]);
    svfloat32_t e1x = svld1_f32(pg, blk->e1x), e1y = svld1_f32(pg, blk->e1y),
                e1z = svld1_f32(pg, blk->e1z);
    svfloat32_t e2x = svld1_f32(pg, blk->e2x), e2y = svld1_f32(pg, blk->e2y),
                e2z = svld1_f32(pg, blk->e2z);
    svfloat32_t px = TRI_SVMLS(pg, svmul_f32_x(pg, diry, e2z), dirz, e2y);
    svfloat32_t py = TRI_SVMLS(pg, svmul_f32_x(pg, dirz, e2x), dirx, e2z);
    svfloat32_t pz = TRI_SVMLS(pg, svmul_f32_x(pg, dirx, e2y), diry, e2x);
    svfloat32_t det = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e1x, px),
                                                  e1y, py),
                                  e1z, pz);
    svbool_t valid = tri_det_parallel_sve(pg, e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!svptest_any(pg, valid)) return;
    svfloat32_t inv_det = svdiv_f32_x(pg, svdup_f32(1.0f), det);
    svfloat32_t tvx = svsub_f32_x(pg, svdup_f32(rc->org[0]), svld1_f32(pg, blk->v0x));
    svfloat32_t tvy = svsub_f32_x(pg, svdup_f32(rc->org[1]), svld1_f32(pg, blk->v0y));
    svfloat32_t tvz = svsub_f32_x(pg, svdup_f32(rc->org[2]), svld1_f32(pg, blk->v0z));
    svfloat32_t u = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, tvx, px), tvy, py),
                        tvz, pz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, u, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid, svcmple_f32(pg, u, svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return;
    svfloat32_t qx = TRI_SVMLS(pg, svmul_f32_x(pg, tvy, e1z), tvz, e1y);
    svfloat32_t qy = TRI_SVMLS(pg, svmul_f32_x(pg, tvz, e1x), tvx, e1z);
    svfloat32_t qz = TRI_SVMLS(pg, svmul_f32_x(pg, tvx, e1y), tvy, e1x);
    svfloat32_t v = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, dirx, qx), diry, qy),
                        dirz, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, v, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid,
                      svcmple_f32(pg, svadd_f32_x(pg, u, v), svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return;
    svfloat32_t t = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e2x, qx), e2y, qy),
                        e2z, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, t, svdup_f32(rc->tmin)));
    valid = svand_b_z(pg, valid, svcmplt_f32(pg, t, svdup_f32(*best_t)));
    if (!svptest_any(pg, valid)) return;
    _Alignas(64) float ta[16], ua[16], va[16];
    svst1_f32(pg, ta, svsel_f32(valid, t, svdup_f32(TRI_INF_F)));
    svst1_f32(pg, ua, u);
    svst1_f32(pg, va, v);
    for (int lane = 0; lane < 16; lane++) {
        if (ta[lane] < *best_t) {
            *best_t = ta[lane]; *best_u = ua[lane]; *best_v = va[lane];
            *best_prim = blk->prim_id[lane];
        }
    }
}

static inline int tri_block_occluded_sve16(const lrt_tri16 *blk,
                                           const tri_ray_ctx *rc, float tmax) {
    svbool_t pg = svptrue_b32();
    svfloat32_t dirx = svdup_f32(rc->dir[0]), diry = svdup_f32(rc->dir[1]),
                dirz = svdup_f32(rc->dir[2]);
    svfloat32_t e1x = svld1_f32(pg, blk->e1x), e1y = svld1_f32(pg, blk->e1y),
                e1z = svld1_f32(pg, blk->e1z);
    svfloat32_t e2x = svld1_f32(pg, blk->e2x), e2y = svld1_f32(pg, blk->e2y),
                e2z = svld1_f32(pg, blk->e2z);
    svfloat32_t px = TRI_SVMLS(pg, svmul_f32_x(pg, diry, e2z), dirz, e2y);
    svfloat32_t py = TRI_SVMLS(pg, svmul_f32_x(pg, dirz, e2x), dirx, e2z);
    svfloat32_t pz = TRI_SVMLS(pg, svmul_f32_x(pg, dirx, e2y), diry, e2x);
    svfloat32_t det = TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e1x, px),
                                                  e1y, py),
                                  e1z, pz);
    svbool_t valid = tri_det_parallel_sve(pg, e1x, e1y, e1z, e2x, e2y, e2z, det);
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t inv_det = svdiv_f32_x(pg, svdup_f32(1.0f), det);
    svfloat32_t tvx = svsub_f32_x(pg, svdup_f32(rc->org[0]), svld1_f32(pg, blk->v0x));
    svfloat32_t tvy = svsub_f32_x(pg, svdup_f32(rc->org[1]), svld1_f32(pg, blk->v0y));
    svfloat32_t tvz = svsub_f32_x(pg, svdup_f32(rc->org[2]), svld1_f32(pg, blk->v0z));
    svfloat32_t u = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, tvx, px), tvy, py),
                        tvz, pz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, u, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid, svcmple_f32(pg, u, svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t qx = TRI_SVMLS(pg, svmul_f32_x(pg, tvy, e1z), tvz, e1y);
    svfloat32_t qy = TRI_SVMLS(pg, svmul_f32_x(pg, tvz, e1x), tvx, e1z);
    svfloat32_t qz = TRI_SVMLS(pg, svmul_f32_x(pg, tvx, e1y), tvy, e1x);
    svfloat32_t v = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, dirx, qx), diry, qy),
                        dirz, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, v, svdup_f32(0.0f)));
    valid = svand_b_z(pg, valid,
                      svcmple_f32(pg, svadd_f32_x(pg, u, v), svdup_f32(1.0f)));
    if (!svptest_any(pg, valid)) return 0;
    svfloat32_t t = svmul_f32_x(
        pg, TRI_SVMLA(pg, TRI_SVMLA(pg, svmul_f32_x(pg, e2x, qx), e2y, qy),
                        e2z, qz),
        inv_det);
    valid = svand_b_z(pg, valid, svcmpge_f32(pg, t, svdup_f32(rc->tmin)));
    valid = svand_b_z(pg, valid, svcmplt_f32(pg, t, svdup_f32(tmax))); /* half-open, as scalar */
    return svptest_any(pg, valid);
}

/* One ray vs the 16 child boxes; writes per-slot tnear/tfar to float[16]. */
static inline void tri_bvh16_slab_sve(const lrt_bvh16_node *n,
                                      const tri_ray_ctx *rc, float best_t,
                                      float *tnear_out, float *tfar_out) {
    svbool_t pg = svptrue_b32();
    svfloat32_t orgx = svdup_f32(rc->org[0]), orgy = svdup_f32(rc->org[1]),
                orgz = svdup_f32(rc->org[2]);
    svfloat32_t invdx = svdup_f32(TRI_SINV(rc, 0)), invdy = svdup_f32(TRI_SINV(rc, 1)),
                invdz = svdup_f32(TRI_SINV(rc, 2));
    svfloat32_t tlx = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_x), orgx), invdx);
    svfloat32_t thx = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_x), orgx), invdx);
    svfloat32_t tly = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_y), orgy), invdy);
    svfloat32_t thy = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_y), orgy), invdy);
    svfloat32_t tlz = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->lo_z), orgz), invdz);
    svfloat32_t thz = svmul_f32_x(pg, svsub_f32_x(pg, svld1_f32(pg, n->hi_z), orgz), invdz);
    svfloat32_t tnear = TRI_SVMAX(
        pg, TRI_SVMAX(pg, TRI_SVTN(pg, tlx, thx), TRI_SVTN(pg, tly, thy)),
        TRI_SVMAX(pg, TRI_SVTN(pg, tlz, thz), svdup_f32(rc->tmin)));
    svfloat32_t tfar = TRI_SVMIN(
        pg, TRI_SVMIN(pg, TRI_SVMAX(pg, tlx, thx), TRI_SVMAX(pg, tly, thy)),
        TRI_SVMIN(pg, TRI_SVMAX(pg, tlz, thz), svdup_f32(best_t)));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = svmul_n_f32_x(pg, tfar, TRI_SLAB_K);
#endif
    svst1_f32(pg, tnear_out, tnear);
    svst1_f32(pg, tfar_out, tfar);
}

static int tri_intersect_bvh16_sve(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop_sve_ctx wc;
    if (s->wblk) tri_woop_sve_setup(&rc, &wc);
#endif
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri16 *blocks = (const lrt_tri16 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    const float *wb = s->wblk + (size_t)(blk0 + b) * 160;
                    tri_woop_sve_block(wb, (const uint32_t *)(wb + 144), 16, &wc,
                                       &best_t, &best_u, &best_v, &best_prim);
                    continue;
                }
#endif
                tri_block_isect_sve16(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                      &best_v, &best_prim);
            }
            continue;
        }
        const lrt_bvh16_node *n = &s->nodes16[TRI_REF_NODE(e.ref)];
        _Alignas(64) float tnear[16], tfar[16];
        tri_bvh16_slab_sve(n, &rc, best_t, tnear, tfar);
        int nch = (int)n->nchildren;
        uint32_t hit_ref[16];
        float hit_tn[16];
        int nhit = 0;
        for (int i = 0; i < nch; i++) {
            if (!(tnear[i] <= tfar[i])) continue;
            tri_prefetch_ref(s, n->child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

static int tri_occluded_bvh16_sve(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    float tmax = ray->tmax;
#ifdef LRT_TRI_WATERTIGHT_TRI
    tri_woop_sve_ctx wc;
    if (s->wblk) tri_woop_sve_setup(&rc, &wc);
#endif
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri16 *blocks = (const lrt_tri16 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++) {
#ifdef LRT_TRI_WATERTIGHT_TRI
                if (s->wblk) {
                    const float *wb = s->wblk + (size_t)(blk0 + b) * 160;
                    if (tri_woop_sve_occ(wb, (const uint32_t *)(wb + 144), 16, &wc, tmax))
                        return 1;
                    continue;
                }
#endif
                if (tri_block_occluded_sve16(&blocks[blk0 + b], &rc, tmax)) return 1;
            }
            continue;
        }
        const lrt_bvh16_node *n = &s->nodes16[TRI_REF_NODE(ref)];
        _Alignas(64) float tnear[16], tfar[16];
        tri_bvh16_slab_sve(n, &rc, tmax, tnear, tfar);
        int nch = (int)n->nchildren;
        for (int i = 0; i < nch; i++)
            if (tnear[i] <= tfar[i]) {
                tri_prefetch_ref(s, n->child[i], 8);
                stack[sp++] = n->child[i];
            }
    }
    return 0;
}

/* ===== SVE BVH8Q: 8-bit quantized node bounds (memory-efficient layout) =====
 * Node bounds are 8-bit offsets on a node-local grid (org + q*scale); decode
 * on the fly to fp32 and run the same slab. Leaves are full-precision lrt_tri8
 * (reuse tri_block_isect_sve / tri_block_occluded_sve). Plane = q*scale*invd +
 * (org_node-org_ray)*invd, mirroring tri_bvh8q_slab_avx. 8-of-16 lanes. */
static inline void tri_bvh8q_slab_sve(const lrt_bvh8q_node *n,
                                      const tri_ray_ctx *rc, float best_t,
                                      float *tnear_out, float *tfar_out) {
    svbool_t pg = TRI_SVE_P8();
    svfloat32_t sx = svdup_f32(n->scale[0] * rc->invd[0]);
    svfloat32_t sy = svdup_f32(n->scale[1] * rc->invd[1]);
    svfloat32_t sz = svdup_f32(n->scale[2] * rc->invd[2]);
    svfloat32_t bx = svdup_f32((n->org[0] - rc->org[0]) * rc->invd[0]);
    svfloat32_t by = svdup_f32((n->org[1] - rc->org[1]) * rc->invd[1]);
    svfloat32_t bz = svdup_f32((n->org[2] - rc->org[2]) * rc->invd[2]);
#define TRI_Q8_SVE(arr, s, b) \
    svmla_f32_x(pg, (b), svcvt_f32_u32_x(pg, svld1ub_u32(pg, (arr))), (s))
    svfloat32_t tlx = TRI_Q8_SVE(n->qlo_x, sx, bx);
    svfloat32_t thx = TRI_Q8_SVE(n->qhi_x, sx, bx);
    svfloat32_t tly = TRI_Q8_SVE(n->qlo_y, sy, by);
    svfloat32_t thy = TRI_Q8_SVE(n->qhi_y, sy, by);
    svfloat32_t tlz = TRI_Q8_SVE(n->qlo_z, sz, bz);
    svfloat32_t thz = TRI_Q8_SVE(n->qhi_z, sz, bz);
#undef TRI_Q8_SVE
    svfloat32_t tnear = svmax_f32_x(
        pg, svmax_f32_x(pg, svmin_f32_x(pg, tlx, thx), svmin_f32_x(pg, tly, thy)),
        svmax_f32_x(pg, svmin_f32_x(pg, tlz, thz), svdup_f32(rc->tmin)));
    svfloat32_t tfar = svmin_f32_x(
        pg, svmin_f32_x(pg, svmax_f32_x(pg, tlx, thx), svmax_f32_x(pg, tly, thy)),
        svmin_f32_x(pg, svmax_f32_x(pg, tlz, thz), svdup_f32(best_t)));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = svmul_n_f32_x(pg, tfar, TRI_SLAB_K);
#endif
    svst1_f32(pg, tnear_out, tnear);
    svst1_f32(pg, tfar_out, tfar);
}

static int tri_intersect_bvh8q_sve(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *hit) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                tri_block_isect_sve(&blocks[blk0 + b], &rc, &best_t, &best_u,
                                    &best_v, &best_prim);
            continue;
        }
        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(e.ref)];
        _Alignas(64) float tnear[8], tfar[8];
        tri_bvh8q_slab_sve(n, &rc, best_t, tnear, tfar);
        int nch = (int)n->nchildren;
        uint32_t hit_ref[8];
        float hit_tn[8];
        int nhit = 0;
        for (int i = 0; i < nch; i++) {
            if (!(tnear[i] <= tfar[i])) continue;
            tri_prefetch_ref(s, n->child[i], 8);
            int j = nhit++;
            while (j > 0 && hit_tn[j - 1] > tnear[i]) {
                hit_tn[j] = hit_tn[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tn[j] = tnear[i];
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tn[i];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

/* ===== SVE coherent ray packet: 16 rays vs 1 box/triangle (ray-parallel) =====
 * For coherent batches (e.g. primary camera rays): the packet amortizes node +
 * leaf fetches over 16 rays sharing the traversal. Works for any plain-triangle
 * layout (BVH4/8/8q/16) via tri_node_load. Closest-hit is order-independent, so
 * children are pushed if ANY active ray's interval enters them (within that
 * ray's current best_t). nr in [1,16]; the tail uses a predicate. */
#if LRT_TRI_PACKET_SVE
static void tri_intersect16_sve(const lrt_tri_scene *s, const lrt_ray *rays,
                                lrt_hit *hits, int nr) {
    svbool_t pg = svwhilelt_b32((uint32_t)0, (uint32_t)nr);
    float ox[16], oy[16], oz[16], dx[16], dy[16], dz[16];
    float ix[16], iy[16], iz[16], tmn[16], tmx[16];
    for (int r = 0; r < nr; r++) {
        const lrt_ray *ray = &rays[r];
        ox[r] = ray->org[0]; oy[r] = ray->org[1]; oz[r] = ray->org[2];
        dx[r] = ray->dir[0]; dy[r] = ray->dir[1]; dz[r] = ray->dir[2];
        for (int k = 0; k < 3; k++) {
            float d = ray->dir[k];
            float inv = d != 0.0f ? 1.0f / d : TRI_INVD_MAX;
            if (!(inv >= -TRI_INVD_MAX && inv <= TRI_INVD_MAX))
                inv = copysignf(TRI_INVD_MAX, d == 0.0f ? 1.0f : d);
            (k == 0 ? ix : k == 1 ? iy : iz)[r] = inv;
        }
        tmn[r] = ray->tmin; tmx[r] = ray->tmax;
    }
    svfloat32_t orgx = svld1_f32(pg, ox), orgy = svld1_f32(pg, oy),
                orgz = svld1_f32(pg, oz);
    svfloat32_t dirx = svld1_f32(pg, dx), diry = svld1_f32(pg, dy),
                dirz = svld1_f32(pg, dz);
    svfloat32_t invdx = svld1_f32(pg, ix), invdy = svld1_f32(pg, iy),
                invdz = svld1_f32(pg, iz);
    svfloat32_t tmin = svld1_f32(pg, tmn);
    svfloat32_t best_t = svld1_f32(pg, tmx);
    svfloat32_t best_u = svdup_f32(0.0f), best_v = svdup_f32(0.0f);
    uint32_t best_prim[16];
    for (int r = 0; r < 16; r++) best_prim[r] = LRT_TRI_NO_HIT;
    const int width = s->layout;

    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float e1x = f[3 * width + lane], e1y = f[4 * width + lane],
                          e1z = f[5 * width + lane];
                    float e2x = f[6 * width + lane], e2y = f[7 * width + lane],
                          e2z = f[8 * width + lane];
                    float e1l = sqrtf(e1x * e1x + e1y * e1y + e1z * e1z);
                    float e2l = sqrtf(e2x * e2x + e2y * e2y + e2z * e2z);
                    float sc = e1l + e2l;
                    float rel = TRI_ISECT_DET_EPS_SCALE * sc * sc;
                    rel = rel < TRI_ISECT_DET_EPS_MIN ? TRI_ISECT_DET_EPS_MIN : rel;
                    rel = rel > TRI_ISECT_DET_EPS_MAX ? TRI_ISECT_DET_EPS_MAX : rel;
                    svfloat32_t px = svmls_f32_x(pg, svmul_f32_x(pg, diry, svdup_f32(e2z)), dirz, svdup_f32(e2y));
                    svfloat32_t py = svmls_f32_x(pg, svmul_f32_x(pg, dirz, svdup_f32(e2x)), dirx, svdup_f32(e2z));
                    svfloat32_t pz = svmls_f32_x(pg, svmul_f32_x(pg, dirx, svdup_f32(e2y)), diry, svdup_f32(e2x));
                    svfloat32_t det = svmla_f32_x(pg, svmla_f32_x(pg, svmul_f32_x(pg, px, svdup_f32(e1x)), py, svdup_f32(e1y)), pz, svdup_f32(e1z));
                    svbool_t valid = svcmpgt_f32(pg, svabs_f32_x(pg, det), svdup_f32(rel));
                    if (!svptest_any(pg, valid)) continue;
                    svfloat32_t inv = svdiv_f32_x(pg, svdup_f32(1.0f), det);
                    svfloat32_t tvx = svsub_f32_x(pg, orgx, svdup_f32(f[0 * width + lane]));
                    svfloat32_t tvy = svsub_f32_x(pg, orgy, svdup_f32(f[1 * width + lane]));
                    svfloat32_t tvz = svsub_f32_x(pg, orgz, svdup_f32(f[2 * width + lane]));
                    svfloat32_t u = svmul_f32_x(pg, svmla_f32_x(pg, svmla_f32_x(pg, svmul_f32_x(pg, tvx, px), tvy, py), tvz, pz), inv);
                    valid = svand_b_z(pg, valid, svcmpge_f32(pg, u, svdup_f32(0.0f)));
                    valid = svand_b_z(pg, valid, svcmple_f32(pg, u, svdup_f32(1.0f)));
                    if (!svptest_any(pg, valid)) continue;
                    svfloat32_t qx = svmls_f32_x(pg, svmul_f32_x(pg, tvy, svdup_f32(e1z)), tvz, svdup_f32(e1y));
                    svfloat32_t qy = svmls_f32_x(pg, svmul_f32_x(pg, tvz, svdup_f32(e1x)), tvx, svdup_f32(e1z));
                    svfloat32_t qz = svmls_f32_x(pg, svmul_f32_x(pg, tvx, svdup_f32(e1y)), tvy, svdup_f32(e1x));
                    svfloat32_t vv = svmul_f32_x(pg, svmla_f32_x(pg, svmla_f32_x(pg, svmul_f32_x(pg, dirx, qx), diry, qy), dirz, qz), inv);
                    valid = svand_b_z(pg, valid, svcmpge_f32(pg, vv, svdup_f32(0.0f)));
                    valid = svand_b_z(pg, valid, svcmple_f32(pg, svadd_f32_x(pg, u, vv), svdup_f32(1.0f)));
                    if (!svptest_any(pg, valid)) continue;
                    svfloat32_t t = svmul_f32_x(pg, svmla_f32_x(pg, svmla_f32_x(pg, svmul_f32_x(pg, svdup_f32(e2x), qx), svdup_f32(e2y), qy), svdup_f32(e2z), qz), inv);
                    valid = svand_b_z(pg, valid, svcmpge_f32(pg, t, tmin));
                    svbool_t closer = svand_b_z(pg, valid, svcmplt_f32(pg, t, best_t));
                    if (!svptest_any(pg, closer)) continue;
                    best_t = svsel_f32(closer, t, best_t);
                    best_u = svsel_f32(closer, u, best_u);
                    best_v = svsel_f32(closer, vv, best_v);
                    /* scatter prim id to the lanes that improved */
                    uint32_t cm[16];
                    svst1_u32(pg, cm, svsel_u32(closer, svdup_u32(1), svdup_u32(0)));
                    for (int r = 0; r < nr; r++) if (cm[r]) best_prim[r] = ids[lane];
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        for (int i = 0; i < nv.n && sp < TRI_STACK_SIZE; i++) {
            svfloat32_t tlx = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.lo_x[i]), orgx), invdx);
            svfloat32_t thx = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.hi_x[i]), orgx), invdx);
            svfloat32_t tly = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.lo_y[i]), orgy), invdy);
            svfloat32_t thy = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.hi_y[i]), orgy), invdy);
            svfloat32_t tlz = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.lo_z[i]), orgz), invdz);
            svfloat32_t thz = svmul_f32_x(pg, svsub_f32_x(pg, svdup_f32(nv.hi_z[i]), orgz), invdz);
            svfloat32_t tnear = svmax_f32_x(pg, svmax_f32_x(pg, svmin_f32_x(pg, tlx, thx), svmin_f32_x(pg, tly, thy)), svmax_f32_x(pg, svmin_f32_x(pg, tlz, thz), tmin));
            svfloat32_t tfar = svmin_f32_x(pg, svmin_f32_x(pg, svmax_f32_x(pg, tlx, thx), svmax_f32_x(pg, tly, thy)), svmin_f32_x(pg, svmax_f32_x(pg, tlz, thz), best_t));
#ifdef LRT_TRI_SLAB_INFLATE
            tfar = svmul_n_f32_x(pg, tfar, TRI_SLAB_K);
#endif
            if (svptest_any(pg, svcmple_f32(pg, tnear, tfar))) stack[sp++] = nv.child[i];
        }
    }
    float ta[16], ua[16], va[16];
    svst1_f32(pg, ta, best_t);
    svst1_f32(pg, ua, best_u);
    svst1_f32(pg, va, best_v);
    for (int r = 0; r < nr; r++) {
        hits[r].u = ua[r];
        hits[r].v = va[r];
        hits[r].prim_id = best_prim[r];
        hits[r].t = best_prim[r] != LRT_TRI_NO_HIT ? ta[r] : 0.0f;
    }
}
#endif /* LRT_TRI_PACKET_SVE */

static int tri_occluded_bvh8q_sve(const lrt_tri_scene *s, const lrt_ray *ray) {
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    float tmax = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            const lrt_tri8 *blocks = (const lrt_tri8 *)s->blocks;
            for (uint32_t b = 0; b < nblk; b++)
                if (tri_block_occluded_sve(&blocks[blk0 + b], &rc, tmax)) return 1;
            continue;
        }
        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(ref)];
        _Alignas(64) float tnear[8], tfar[8];
        tri_bvh8q_slab_sve(n, &rc, tmax, tnear, tfar);
        int nch = (int)n->nchildren;
        for (int i = 0; i < nch; i++)
            if (tnear[i] <= tfar[i]) {
                tri_prefetch_ref(s, n->child[i], 8);
                stack[sp++] = n->child[i];
            }
    }
    return 0;
}

#endif /* LRT_TRI_HAS_SVE */

/* ========================================================================= */
/* fp64 high-precision triangle query (HPC visualization).                   */
/* Traverses the existing fp32 BVH (bounds promoted to double for a fully     */
/* fp64-arithmetic slab) and runs the leaf Moller-Trumbore in double         */
/* precision so t/u/v keep fp64 resolution along an fp64 ray. The leaf is     */
/* SVE 8-wide fp64 on A64FX (svfloat64, svwhilelt_b64 over the block width),  */
/* scalar double elsewhere. Triangle vertices are the build's fp32 values.    */
/* ========================================================================= */
typedef struct tri_ray_ctx_hp {
    double org[3], dir[3], invd[3];
    double sinv[3]; /* +inf for d == 0: the robust-slab NaN-drop semantics */
    double tmin;
} tri_ray_ctx_hp;

#define TRI_INVD_MAX_HP 1e300

static inline void tri_ray_setup_hp(const lrt_ray_hp *ray, tri_ray_ctx_hp *rc) {
    for (int k = 0; k < 3; k++) {
        rc->org[k] = ray->org[k];
        rc->dir[k] = ray->dir[k];
        double inv = ray->dir[k] != 0.0 ? 1.0 / ray->dir[k] : TRI_INVD_MAX_HP;
        if (!(inv >= -TRI_INVD_MAX_HP && inv <= TRI_INVD_MAX_HP))
            inv = copysign(TRI_INVD_MAX_HP, ray->dir[k] == 0.0 ? 1.0 : ray->dir[k]);
        rc->invd[k] = inv;
        rc->sinv[k] = ray->dir[k] == 0.0 ? INFINITY : inv;
    }
    rc->tmin = ray->tmin;
}

static inline double tri_mind(double a, double b) { return a < b ? a : b; }
static inline double tri_maxd(double a, double b) { return a > b ? a : b; }

/* fp64 slab for child slot i of SoA float bounds (promoted to double). */
static inline int tri_slab_hp(const float *lo_x, const float *lo_y,
                              const float *lo_z, const float *hi_x,
                              const float *hi_y, const float *hi_z, int i,
                              const tri_ray_ctx_hp *rc, double t_best,
                              double *tnear_out) {
    double tlx = ((double)lo_x[i] - rc->org[0]) * rc->sinv[0];
    double thx = ((double)hi_x[i] - rc->org[0]) * rc->sinv[0];
    double tly = ((double)lo_y[i] - rc->org[1]) * rc->sinv[1];
    double thy = ((double)hi_y[i] - rc->org[1]) * rc->sinv[1];
    double tlz = ((double)lo_z[i] - rc->org[2]) * rc->sinv[2];
    double thz = ((double)hi_z[i] - rc->org[2]) * rc->sinv[2];
    double tnx = tri_mind(thx, tlx), tfx = tri_maxd(tlx, thx);
    double tny = tri_mind(thy, tly), tfy = tri_maxd(tly, thy);
    double tnz = tri_mind(thz, tlz), tfz = tri_maxd(tlz, thz);
    double tnear = tri_maxd(tri_maxd(tnx, tny), tri_maxd(tnz, rc->tmin));
    double tfar = tri_mind(tri_mind(tfx, tfy), tri_mind(tfz, t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = tfar * (double)TRI_SLAB_K;
#endif
    *tnear_out = tnear;
    return tnear <= tfar;
}

/* fp64 Woop leaf: the scalar `tri_woop_one` sheared-space test in double, on
 * the exact stored vertices of a vertex-format block. It is the fp64
 * counterpart of the fp32 SIMD leaf: no det epsilon, and on a shared edge the
 * two triangles evaluate the same double expression up to sign, so the test
 * is watertight whenever the fp64 ray itself meets the surface. */
static inline int tri_woop_one_hp(const double o[3], const double d[3],
                                  const double v0[3], const double v1[3],
                                  const double v2[3], double tmin, double tbest,
                                  double *t, double *u, double *v) {
    double a0 = fabs(d[0]), a1 = fabs(d[1]), a2 = fabs(d[2]);
    int kz = 0;
    if (a1 > a0) kz = 1;
    if (a2 > a0 && a2 > a1) kz = 2;
    int kx = kz + 1;
    if (kx == 3) kx = 0;
    int ky = kx + 1;
    if (ky == 3) ky = 0;
    if (d[kz] < 0.0) { int tmp = kx; kx = ky; ky = tmp; }
    double sx = d[kx] / d[kz], sy = d[ky] / d[kz], sz = 1.0 / d[kz];
    double ax = v0[kx] - o[kx], ay = v0[ky] - o[ky], az = v0[kz] - o[kz];
    double bx = v1[kx] - o[kx], by = v1[ky] - o[ky], bz = v1[kz] - o[kz];
    double cx = v2[kx] - o[kx], cy = v2[ky] - o[ky], cz = v2[kz] - o[kz];
    ax = ax - sx * az; ay = ay - sy * az;
    bx = bx - sx * bz; by = by - sy * bz;
    cx = cx - sx * cz; cy = cy - sy * cz;
    double ue = cx * by - cy * bx;
    double ve = ax * cy - ay * cx;
    double we = bx * ay - by * ax;
    if ((ue < 0.0 || ve < 0.0 || we < 0.0) &&
        (ue > 0.0 || ve > 0.0 || we > 0.0)) return 0;
    double det = ue + ve + we;
    if (det == 0.0) return 0;
    double tt = (ue * (sz * az) + ve * (sz * bz) + we * (sz * cz)) / det;
    if (!(tt >= tmin && tt < tbest)) return 0;
    *t = tt;
    *u = ve / det;
    *v = we / det;
    return 1;
}

/* fp64 leaf Moller-Trumbore over a generic-width block (f = 9 float arrays of
 * `bw` lanes), arithmetic in double. Updates best in place. */
static inline void tri_block_isect_hp(const float *f, int bw,
                                      const tri_ray_ctx_hp *rc, double *best_t,
                                      double *best_u, double *best_v,
                                      uint32_t *best_prim, const uint32_t *prim, int vf) {
    /* Promote the block lanes to double scratch (bw <= 8). A vertex-format
     * block gives the edges as fl(v1 - v0), bit-identical to the stored ones. */
    double v0x[8], v0y[8], v0z[8], e1x[8], e1y[8], e1z[8], e2x[8], e2y[8], e2z[8];
    for (int l = 0; l < bw; l++) {
        float a0 = f[0 * bw + l], a1 = f[1 * bw + l], a2 = f[2 * bw + l];
        float b0 = f[3 * bw + l], b1 = f[4 * bw + l], b2 = f[5 * bw + l];
        float c0 = f[6 * bw + l], c1 = f[7 * bw + l], c2 = f[8 * bw + l];
        if (vf) {
            b0 = b0 - a0; b1 = b1 - a1; b2 = b2 - a2;
            c0 = c0 - a0; c1 = c1 - a1; c2 = c2 - a2;
        }
        v0x[l] = a0; v0y[l] = a1; v0z[l] = a2;
        e1x[l] = b0; e1y[l] = b1; e1z[l] = b2;
        e2x[l] = c0; e2y[l] = c1; e2z[l] = c2;
    }
    double ta[8], ua[8], va[8];
    if (vf) {
        /* Watertight fp64 leaf on the exact vertices. */
        for (int l = 0; l < bw; l++) {
            if (prim[l] == LRT_TRI_NO_HIT) continue;
            double w0[3] = {v0x[l], v0y[l], v0z[l]};
            double w1[3] = {(double)f[3 * bw + l], (double)f[4 * bw + l],
                            (double)f[5 * bw + l]};
            double w2[3] = {(double)f[6 * bw + l], (double)f[7 * bw + l],
                            (double)f[8 * bw + l]};
            double tt, uu, vv;
            if (tri_woop_one_hp(rc->org, rc->dir, w0, w1, w2, rc->tmin, *best_t,
                                &tt, &uu, &vv)) {
                *best_t = tt;
                *best_u = uu;
                *best_v = vv;
                *best_prim = prim[l];
            }
        }
        return;
    }
#if LRT_TRI_HAS_SVE
    svbool_t pg = svwhilelt_b64((uint64_t)0, (uint64_t)bw);
    svfloat64_t dx = svdup_f64(rc->dir[0]), dy = svdup_f64(rc->dir[1]),
                dz = svdup_f64(rc->dir[2]);
    svfloat64_t E1x = svld1_f64(pg, e1x), E1y = svld1_f64(pg, e1y),
                E1z = svld1_f64(pg, e1z);
    svfloat64_t E2x = svld1_f64(pg, e2x), E2y = svld1_f64(pg, e2y),
                E2z = svld1_f64(pg, e2z);
    svfloat64_t px = svmls_f64_x(pg, svmul_f64_x(pg, dy, E2z), dz, E2y);
    svfloat64_t py = svmls_f64_x(pg, svmul_f64_x(pg, dz, E2x), dx, E2z);
    svfloat64_t pz = svmls_f64_x(pg, svmul_f64_x(pg, dx, E2y), dy, E2x);
    svfloat64_t det = svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, E1x, px),
                                                  E1y, py),
                                  E1z, pz);
    /* relative parallel-det cull (double) */
    svfloat64_t e1l2 = svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, E1x, E1x),
                                                   E1y, E1y),
                                   E1z, E1z);
    svfloat64_t e2l2 = svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, E2x, E2x),
                                                   E2y, E2y),
                                   E2z, E2z);
    svfloat64_t z0 = svdup_f64(0.0);
    svfloat64_t scl = svadd_f64_x(pg, svsqrt_f64_x(pg, svmax_f64_x(pg, e1l2, z0)),
                                  svsqrt_f64_x(pg, svmax_f64_x(pg, e2l2, z0)));
    svfloat64_t rel = svmul_f64_x(pg, svdup_f64((double)TRI_ISECT_DET_EPS_SCALE),
                                  svmul_f64_x(pg, scl, scl));
    rel = svmax_f64_x(pg, svdup_f64((double)TRI_ISECT_DET_EPS_MIN), rel);
    rel = svmin_f64_x(pg, svdup_f64((double)TRI_ISECT_DET_EPS_MAX), rel);
    svbool_t valid = svcmpgt_f64(pg, svabs_f64_x(pg, det), rel);
    svfloat64_t inv = svdiv_f64_x(pg, svdup_f64(1.0), det);
    svfloat64_t tvx = svsub_f64_x(pg, svdup_f64(rc->org[0]), svld1_f64(pg, v0x));
    svfloat64_t tvy = svsub_f64_x(pg, svdup_f64(rc->org[1]), svld1_f64(pg, v0y));
    svfloat64_t tvz = svsub_f64_x(pg, svdup_f64(rc->org[2]), svld1_f64(pg, v0z));
    svfloat64_t U = svmul_f64_x(
        pg, svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, tvx, px), tvy, py),
                        tvz, pz),
        inv);
    valid = svand_b_z(pg, valid, svcmpge_f64(pg, U, svdup_f64(0.0)));
    valid = svand_b_z(pg, valid, svcmple_f64(pg, U, svdup_f64(1.0)));
    svfloat64_t qx = svmls_f64_x(pg, svmul_f64_x(pg, tvy, E1z), tvz, E1y);
    svfloat64_t qy = svmls_f64_x(pg, svmul_f64_x(pg, tvz, E1x), tvx, E1z);
    svfloat64_t qz = svmls_f64_x(pg, svmul_f64_x(pg, tvx, E1y), tvy, E1x);
    svfloat64_t V = svmul_f64_x(
        pg, svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, dx, qx), dy, qy),
                        dz, qz),
        inv);
    valid = svand_b_z(pg, valid, svcmpge_f64(pg, V, svdup_f64(0.0)));
    valid = svand_b_z(pg, valid,
                      svcmple_f64(pg, svadd_f64_x(pg, U, V), svdup_f64(1.0)));
    svfloat64_t T = svmul_f64_x(
        pg, svmla_f64_x(pg, svmla_f64_x(pg, svmul_f64_x(pg, E2x, qx), E2y, qy),
                        E2z, qz),
        inv);
    valid = svand_b_z(pg, valid, svcmpge_f64(pg, T, svdup_f64(rc->tmin)));
    svst1_f64(pg, ta, svsel_f64(valid, T, svdup_f64((double)TRI_INF_F)));
    svst1_f64(pg, ua, U);
    svst1_f64(pg, va, V);
#else
    for (int l = 0; l < bw; l++) {
        double px = rc->dir[1] * e2z[l] - rc->dir[2] * e2y[l];
        double py = rc->dir[2] * e2x[l] - rc->dir[0] * e2z[l];
        double pz = rc->dir[0] * e2y[l] - rc->dir[1] * e2x[l];
        double det = e1x[l] * px + e1y[l] * py + e1z[l] * pz;
        double e1l = sqrt(e1x[l] * e1x[l] + e1y[l] * e1y[l] + e1z[l] * e1z[l]);
        double e2l = sqrt(e2x[l] * e2x[l] + e2y[l] * e2y[l] + e2z[l] * e2z[l]);
        double scl = e1l + e2l;
        double rel = (double)TRI_ISECT_DET_EPS_SCALE * scl * scl;
        rel = tri_maxd((double)TRI_ISECT_DET_EPS_MIN, rel);
        rel = tri_mind((double)TRI_ISECT_DET_EPS_MAX, rel);
        ta[l] = (double)TRI_INF_F;
        if (!(fabs(det) > rel)) continue;
        double inv = 1.0 / det;
        double tvx = rc->org[0] - v0x[l], tvy = rc->org[1] - v0y[l],
               tvz = rc->org[2] - v0z[l];
        double uu = (tvx * px + tvy * py + tvz * pz) * inv;
        if (!(uu >= 0.0 && uu <= 1.0)) continue;
        double qx = tvy * e1z[l] - tvz * e1y[l];
        double qy = tvz * e1x[l] - tvx * e1z[l];
        double qz = tvx * e1y[l] - tvy * e1x[l];
        double vv = (rc->dir[0] * qx + rc->dir[1] * qy + rc->dir[2] * qz) * inv;
        if (!(vv >= 0.0 && uu + vv <= 1.0)) continue;
        double tt = (e2x[l] * qx + e2y[l] * qy + e2z[l] * qz) * inv;
        if (tt < rc->tmin) continue;
        ta[l] = tt;
        ua[l] = uu;
        va[l] = vv;
    }
#endif
    for (int l = 0; l < bw; l++) {
        if (ta[l] < *best_t) {
            *best_t = ta[l];
            *best_u = ua[l];
            *best_v = va[l];
            *best_prim = prim[l];
        }
    }
}

static int tri_intersect_hp(const lrt_tri_scene *s, const lrt_ray_hp *ray,
                            lrt_hit_hp *hit) {
    tri_ray_ctx_hp rc;
    tri_ray_setup_hp(ray, &rc);
    int bw = s->layout; /* 4 or 8 */
    double best_t = ray->tmax, best_u = 0.0, best_v = 0.0;
    uint32_t best_prim = LRT_TRI_NO_HIT;

    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = (float)rc.tmin;
    sp++;

    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if ((double)e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f =
                    tri_block_floats(s->blocks, blk0 + b, bw);
                const uint32_t *prim = (const uint32_t *)(f + 9 * bw);
                tri_block_isect_hp(f, bw, &rc, &best_t, &best_u, &best_v,
                                   &best_prim, prim, tri_vfmt(s));
            }
            continue;
        }
        if (bw == 8) {
            const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(e.ref)];
            int nch = (int)n->nchildren;
            uint32_t hit_ref[8];
            double hit_tn[8];
            int nhit = 0;
            for (int i = 0; i < nch; i++) {
                double tnear;
                if (tri_slab_hp(n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y,
                                n->hi_z, i, &rc, best_t, &tnear)) {
                    int j = nhit++;
                    while (j > 0 && hit_tn[j - 1] > tnear) {
                        hit_tn[j] = hit_tn[j - 1];
                        hit_ref[j] = hit_ref[j - 1];
                        j--;
                    }
                    hit_tn[j] = tnear;
                    hit_ref[j] = n->child[i];
                }
            }
            for (int i = nhit - 1; i >= 0; i--) {
                stack[sp].ref = hit_ref[i];
                stack[sp].tnear = (float)hit_tn[i];
                sp++;
            }
        } else {
            const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(e.ref)];
            int nch = (int)n->nchildren;
            uint32_t hit_ref[4];
            double hit_tn[4];
            int nhit = 0;
            for (int i = 0; i < nch; i++) {
                double tnear;
                if (tri_slab_hp(n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y,
                                n->hi_z, i, &rc, best_t, &tnear)) {
                    int j = nhit++;
                    while (j > 0 && hit_tn[j - 1] > tnear) {
                        hit_tn[j] = hit_tn[j - 1];
                        hit_ref[j] = hit_ref[j - 1];
                        j--;
                    }
                    hit_tn[j] = tnear;
                    hit_ref[j] = n->child[i];
                }
            }
            for (int i = nhit - 1; i >= 0; i--) {
                stack[sp].ref = hit_ref[i];
                stack[sp].tnear = (float)hit_tn[i];
                sp++;
            }
        }
    }

    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

/* ------------------------------------------------------------------------- */
/* Public API.                                                               */
/* ------------------------------------------------------------------------- */

static void tri_set_err(lrt_result *err, lrt_result v) {
    if (err) *err = v;
}

/* Count the wide nodes and leaf blocks tri_collapse will emit, by mirroring its
 * grouping logic exactly (no writes). Lets the builders allocate the exact
 * sizes instead of the ntris worst-case upper bound, which otherwise reserves
 * ~5x the address space the tree actually uses (resident memory is unaffected
 * - the tail is never touched - but the virtual/committed reservation is). */
static void tri_collapse_count(const tri_build_ctx *bc, int width,
                               uint32_t b_idx, uint32_t *nodes,
                               uint32_t *blocks) {
    const tri_bnode *bn = &bc->bnodes[b_idx];
    if (bn->count > 0) {
        *blocks += (bn->count + (uint32_t)width - 1u) / (uint32_t)width;
        return;
    }
    uint32_t set[16]; /* up to BVH16 width */
    int n = 0;
    set[n++] = bn->a;
    set[n++] = bn->b;
    while (n < width) {
        int expand = -1;
        float best_area = -1.0f;
        for (int i = 0; i < n; i++) {
            const tri_bnode *m = &bc->bnodes[set[i]];
            if (m->count > 0) continue;
            float area = tri_surface_area(m->lo, m->hi);
            if (area > best_area) {
                best_area = area;
                expand = i;
            }
        }
        if (expand < 0) break;
        const tri_bnode *m = &bc->bnodes[set[expand]];
        set[expand] = m->a;
        set[n++] = m->b;
    }
    *nodes += 1;
    for (int i = 0; i < n; i++)
        tri_collapse_count(bc, width, set[i], nodes, blocks);
}

/* Exact (node_cap, block_cap) for a collapse of bc's tree rooted at b_root.
 * Clamped to >= 1 so the allocations are never zero-sized. */
static void tri_collapse_caps(const tri_build_ctx *bc, int width,
                              uint32_t b_root, uint32_t *node_cap,
                              uint32_t *block_cap) {
    uint32_t nn = 0, bb = 0;
    tri_collapse_count(bc, width, b_root, &nn, &bb);
    *node_cap = nn ? nn : 1u;
    *block_cap = bb ? bb : 1u;
}

/* Collapse bc's binary tree (root b_root) into s's already-allocated wide
 * nodes/blocks, fill stats + root AABB. s->layout/quantized must be set.
 * Returns 1 on failure (capacity overflow). Used by the AABB-driven builders
 * (user, sphere); the triangle/curve builders inline the same steps. */
static int tri_collapse_into(lrt_tri_scene *s, tri_build_ctx *bc,
                             uint32_t b_root, uint32_t node_cap,
                             uint32_t block_cap) {
    tri_collapse_ctx cc;
    memset(&cc, 0, sizeof(cc));
    cc.bc = bc;
    cc.s = s;
    cc.node_cap = node_cap;
    cc.block_cap = block_cap;
    cc.width = s->layout;
    cc.quantized = s->quantized;
    cc.qnode = s->qnode;
    const tri_bnode *rootn = &bc->bnodes[b_root];
    cc.root_area = tri_surface_area(rootn->lo, rootn->hi);
    if (cc.root_area <= 0.0f) cc.root_area = 1.0f;
    for (int a = 0; a < 3; a++) {
        s->root_lo[a] = rootn->lo[a];
        s->root_hi[a] = rootn->hi[a];
    }
    if (rootn->count > 0) {
        s->root = tri_emit_leaf(&cc, rootn);
    } else {
        s->root = tri_collapse(&cc, b_root, 0);
    }
    if (cc.failed) return 1;
    s->stats.node_count = s->node_count;
    s->stats.leaf_count = cc.leaf_count;
    s->stats.max_depth = cc.max_depth;
    size_t node_size = s->layout == 4    ? sizeof(lrt_bvh4_node)
                       : s->layout == 16 ? sizeof(lrt_bvh16_node)
                       : s->quantized    ? sizeof(lrt_bvh8q_node)
                                         : sizeof(lrt_bvh8_node);
    s->stats.memory_bytes = (size_t)s->node_count * node_size +
                            (size_t)s->block_count * s->block_stride;
    s->stats.sah_cost = (float)(TRI_TRAV_COST * cc.sah_inner +
                                TRI_ISECT_COST * cc.sah_leaf);
    return 0;
}

#ifdef LRT_TRI_LEAF_BOX_EXACT
static lrt_result tri_refit_propagate(lrt_tri_scene *s);
#endif
static lrt_tri_scene *tri_scene_build_impl(const float *vertices, size_t ntris,
                                           const lrt_tri_build_options *opts,
                                           const uint32_t *morton_override,
                                           const uint32_t *vidx,
                                           lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!vertices || ntris == 0 || ntris > 0x07FFFFFFu) {
        /* leaf-ref encoding: block index needs 27 bits -> <= ~134M blocks */
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }

    lrt_tri_build_options o;
    if (opts) {
        o = *opts;
    } else {
        memset(&o, 0, sizeof(o));
        o.quality = LRT_TRI_BUILD_DEFAULT;
        o.layout = LRT_TRI_LAYOUT_AUTO;
    }

    int layout;
    int quantized = 0;
    int qnode = 0;
    if (o.layout == LRT_TRI_LAYOUT_BVH4) {
        layout = 4;
    } else if (o.layout == LRT_TRI_LAYOUT_BVH8) {
        layout = 8;
    } else if (o.layout == LRT_TRI_LAYOUT_BVH8Q) {
        layout = 8;
        quantized = 1;
    } else if (o.layout == LRT_TRI_LAYOUT_BVH8_QF8) {
        layout = 8;
        quantized = 1;
        qnode = 1; /* E4M3 node bounds */
    } else if (o.layout == LRT_TRI_LAYOUT_BVH8_Q4) {
        layout = 8;
        quantized = 1;
        qnode = 2; /* 4-bit node bounds */
    } else if (o.layout == LRT_TRI_LAYOUT_BVH16) {
        layout = 16; /* A64FX SVE: fills all 16 fp32 lanes */
    } else {
        /* AUTO: BVH4. Measured on Zen 1 (mandelbulb, 128k tris, primary and
         * incoherent rays, 1 and 16 threads), BVH4 matches or beats BVH8:
         * 256-bit ops execute as 2x128-bit there, so the wider node test
         * gains nothing while 256-byte nodes cost more bandwidth. Pass
         * LRT_TRI_LAYOUT_BVH8 explicitly on CPUs with a native 256-bit
         * datapath (incl. A64FX/SVE, which has a native 512-bit datapath and a
         * tri_intersect_bvh8_sve path). AUTO stays BVH4 (the NEON leaf) for a
         * conservative, predictable default; benchmarks select BVH8 directly. */
        layout = 4;
    }
#if !LRT_TRI_HAS_AVX2
    if (qnode != 0) { /* q4/fp8 node kernels are AVX2-only */
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
#endif
#if !LRT_TRI_HAS_SVE
    if (layout == 16) { /* BVH16 has no scalar traversal; needs SVE */
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
#endif

    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    /* --- Precompute pass: per-tri bounds + centroids. --- */
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.verts = vertices;
    bc.vidx = vidx; /* NULL => flat soup; else indexed gather (tri_fetch9) */
    bc.ntris = ntris;
    bc.max_leaf = max_leaf;
    bc.block_shift = layout == 16 ? 4u : layout == 8 ? 3u : 2u;
    bc.quality = o.quality;

    size_t n3 = ntris * 3;
    bc.plo = (float *)malloc(n3 * sizeof(float));
    bc.phi = (float *)malloc(n3 * sizeof(float));
    bc.cen = (float *)malloc(n3 * sizeof(float));
    bc.indices = (uint32_t *)malloc(ntris * sizeof(uint32_t));
    /* 2*ntris covers any binary tree; +512 absorbs the per-task rounding of
     * the parallel builder's arena slices (2k vs the exact 2k-1). Spatial
     * splits (HQ) duplicate references, so their tree is bounded by the ref
     * capacity instead. Computed in uint64_t to avoid uint32_t overflow. */
    uint64_t bnode_cap64 = (o.quality == LRT_TRI_BUILD_HQ)
                               ? (uint64_t)2 * ntris * TRI_SBVH_SPLIT_FACTOR + 512ull
                               : (uint64_t)2 * ntris + 512ull;
    if (bnode_cap64 > 0x7FFFFFFFu) bnode_cap64 = 0x7FFFFFFFu;
    uint32_t bnode_cap = (uint32_t)bnode_cap64;
    bc.node_next = 0;
    bc.node_end = bnode_cap;
    bc.bnodes = (tri_bnode *)malloc((size_t)bnode_cap * sizeof(tri_bnode));
    if (!bc.plo || !bc.phi || !bc.cen || !bc.indices || !bc.bnodes) {
        free(bc.plo);
        free(bc.phi);
        free(bc.cen);
        free(bc.indices);
        free(bc.bnodes);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && ntris >= 4096) {
        bc.par_threads = num_threads;
        bc.par_scratch = (uint32_t *)malloc(ntris * sizeof(uint32_t));
        /* scratch failure just disables the parallel partition path */
        if (!bc.par_scratch) bc.par_threads = 0;
    }
#endif

    int bad_input = tri_precompute(&bc, num_threads);
    if (bad_input) {
        free(bc.plo);
        free(bc.phi);
        free(bc.cen);
        free(bc.indices);
        free(bc.bnodes);
        free(bc.par_scratch);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    /* --- LBVH preprocessing (LRT_TRI_BUILD_FAST): Morton sort. --- */
    uint64_t *lbvh_keys = NULL, *lbvh_tmp = NULL;
    if (o.quality == LRT_TRI_BUILD_FAST) {
        lbvh_keys = (uint64_t *)malloc(ntris * sizeof(uint64_t));
        lbvh_tmp = (uint64_t *)malloc(ntris * sizeof(uint64_t));
        if (!lbvh_keys || !lbvh_tmp) {
            free(lbvh_keys);
            free(lbvh_tmp);
            free(bc.plo);
            free(bc.phi);
            free(bc.cen);
            free(bc.indices);
            free(bc.bnodes);
            free(bc.par_scratch);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        if (morton_override) {
            /* GPU-assisted build: take the 30-bit Morton codes from the caller
             * (computed on the GPU) instead of encoding them on the CPU. */
            for (size_t i = 0; i < ntris; i++)
                lbvh_keys[i] =
                    ((uint64_t)(morton_override[i] & 0x3FFFFFFFu) << 32) |
                    (uint64_t)i;
        } else {
            tri_morton_encode(&bc, lbvh_keys, num_threads);
        }
        const uint64_t *sorted = tri_radix_sort_keys(lbvh_keys, lbvh_tmp, ntris);
        for (size_t i = 0; i < ntris; i++) {
            bc.indices[i] = (uint32_t)sorted[i];
        }
        bc.lbvh_keys = sorted;
        uint32_t bw = 1u << bc.block_shift;
        bc.lbvh_leaf = 2u * bw;
        if (bc.lbvh_leaf > max_leaf) bc.lbvh_leaf = max_leaf;
        /* Triangle fast builds use fixed-size leaves: every leaf fills its
         * leaf blocks (two blocks of bw lanes) except the final one, instead
         * of carrying padding lanes from arbitrary binary-split sizes. */
        bc.lbvh_chunked = 1;
    }

    /* --- Binary build (parallel when num_threads > 1; HQ/SBVH is serial). */
    uint32_t emit_total = (uint32_t)ntris;
    uint32_t b_root;
    if (o.quality == LRT_TRI_BUILD_HQ) {
        b_root = tri_build_sbvh(&bc, &emit_total);
    } else if (o.quality == LRT_TRI_BUILD_FAST) {
        b_root = tri_build_lbvh(&bc, num_threads);
    } else {
        b_root = tri_build_binary(&bc, num_threads);
    }

    lrt_tri_scene *s = NULL;
    if (!bc.failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc.failed = 1;
    }

    if (!bc.failed) {
        s->layout = layout;
        s->quantized = quantized;
        s->qnode = qnode;
        s->block_stride = (uint32_t)tri_block_size(layout);
        s->original_ntris = (uint32_t)ntris;
        /* Allocate exactly what the collapse will emit (vs the ntris worst-case
         * bound, which over-reserves ~5x the address space). */
        uint32_t node_cap, block_cap;
        tri_collapse_caps(&bc, layout, b_root, &node_cap, &block_cap);
        (void)emit_total;
        if (layout == 4) {
            s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        } else if (layout == 16) {
            s->nodes16 = (lrt_bvh16_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh16_node));
        } else if (qnode == 2) {
            s->nodes8q4 = (lrt_bvh8q4_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh8q4_node));
        } else if (quantized) {
            s->nodes8q = (lrt_bvh8q_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh8q_node));
        } else {
            s->nodes8 = (lrt_bvh8_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh8_node));
        }
        s->blocks = tri_aligned_alloc(
            64, (size_t)block_cap * s->block_stride);
        if ((!s->nodes4 && !s->nodes8 && !s->nodes8q && !s->nodes8q4 &&
             !s->nodes16) ||
            !s->blocks) {
            bc.failed = 1;
        } else {
            tri_collapse_ctx cc;
            memset(&cc, 0, sizeof(cc));
            cc.bc = &bc;
            cc.s = s;
            cc.node_cap = node_cap;
            cc.block_cap = block_cap;
            cc.width = layout;
            cc.quantized = quantized;
            cc.qnode = s->qnode;
            const tri_bnode *rootn = &bc.bnodes[b_root];
            cc.root_area = tri_surface_area(rootn->lo, rootn->hi);
            if (cc.root_area <= 0.0f) cc.root_area = 1.0f;
            for (int a = 0; a < 3; a++) {
                s->root_lo[a] = rootn->lo[a];
                s->root_hi[a] = rootn->hi[a];
            }

            if (rootn->count > 0) {
                s->root = tri_emit_leaf(&cc, rootn);
            } else {
                s->root = tri_collapse(&cc, b_root, 0);
            }
            if (cc.failed) {
                bc.failed = 1;
            } else {
                s->stats.node_count = s->node_count;
                s->stats.leaf_count = cc.leaf_count;
                s->stats.max_depth = cc.max_depth;
                size_t node_size = layout == 4   ? sizeof(lrt_bvh4_node)
                                   : qnode == 2  ? sizeof(lrt_bvh8q4_node)
                                   : quantized   ? sizeof(lrt_bvh8q_node)
                                                 : sizeof(lrt_bvh8_node);
                s->stats.memory_bytes =
                    (size_t)s->node_count * node_size +
                    (size_t)s->block_count * s->block_stride;
                s->stats.sah_cost = (float)(TRI_TRAV_COST * cc.sah_inner +
                                            TRI_ISECT_COST * cc.sah_leaf);
            }
        }
    }

    free(bc.plo);
    free(bc.phi);
    free(bc.cen);
    free(bc.indices);
    free(bc.bnodes);
    free(bc.par_scratch);
    free(lbvh_keys);
    free(lbvh_tmp);

    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

#if LRT_TRI_HAS_AVX2
    s->kernel_name = layout == 4    ? "bvh4/sse4"
                     : quantized    ? "bvh8q/avx2"
                                    : "bvh8/avx2";
#elif LRT_TRI_NEON_SHIM
    /* ARM: BVH4 via the SSE->NEON shim, BVH8 via the native SVE path. */
    s->kernel_name = layout == 4 ? "bvh4/neon"
                     : layout == 16 ? "bvh16/sve"
                     : quantized ? (LRT_TRI_HAS_SVE ? "bvh8q/sve" : "bvh8q/scalar")
                                 : (LRT_TRI_HAS_SVE ? "bvh8/sve" : "bvh8/scalar");
#elif LRT_TRI_HAS_SSE4
    s->kernel_name = layout == 4    ? "bvh4/sse4"
                     : quantized    ? "bvh8q/scalar"
                                    : "bvh8/scalar";
#else
    s->kernel_name = layout == 4    ? "bvh4/scalar"
                     : quantized    ? "bvh8q/scalar"
                                    : "bvh8/scalar";
#endif
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->prim_kind == TRI_PRIM_TRI) {
        float *wv = (float *)malloc(ntris * 9 * sizeof(float));
        if (!wv) {
            lrt_tri_scene_free(s);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        for (size_t i = 0; i < ntris; i++) {
            float buf[9];
            memcpy(&wv[i * 9], tri_fetch9(vertices, vidx, i, buf), 9 * sizeof(float));
        }
        int okw = tri_build_wblk(s, wv, ntris);
        free(wv); /* wblk is the only copy kept */
        if (!okw) {
            lrt_tri_scene_free(s);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
    }
#endif
#ifdef LRT_TRI_LEAF_BOX_EXACT
    /* Re-derive every node box bottom-up from the stored leaf triangles (exact,
     * outward-bracketed corners), so each child box contains the triangle the
     * intersector actually tests. SBVH (HQ) is skipped: its clipped leaf boxes
     * intentionally cover only part of a triangle. */
    if (s->prim_kind == TRI_PRIM_TRI && o.quality != LRT_TRI_BUILD_HQ &&
        (layout == 4 || (layout == 8 && !quantized && !s->qnode))) {
        if (tri_refit_propagate(s) != LRT_RESULT_OK) {
            lrt_tri_scene_free(s);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        s->wbox_exact = tri_vfmt(s); /* boxes = exact min/max of exact vertices */
    }
#endif
    tri_build_prim2slot(s);
    return s;
}

lrt_tri_scene *lrt_tri_scene_build(const float *vertices, size_t ntris,
                                   const lrt_tri_build_options *opts,
                                   lrt_result *err) {
    return tri_scene_build_impl(vertices, ntris, opts, NULL, NULL, err);
}

/* Indexed build: `vertices` is a unique-vertex array (3 floats each, nverts of
 * them) and `indices` is 3*ntris vertex ids. Byte-identical to passing the
 * de-indexed soup to lrt_tri_scene_build -- the build gathers each triangle's 3
 * vertices through `indices` (tri_fetch9) instead of reading a pre-expanded
 * soup, so the caller need not materialize 9*ntris floats. prim_id in the BVH is
 * still the triangle index 0..ntris-1, so per-triangle caller data (color,
 * material, face map) indexes unchanged. The de-indexed leaf is identical, so
 * lrt_tri_get_verts works the same. */
lrt_tri_scene *lrt_tri_scene_build_indexed(const float *vertices, size_t nverts,
                                           const uint32_t *indices, size_t ntris,
                                           const lrt_tri_build_options *opts,
                                           lrt_result *err) {
    if (!vertices || !indices || ntris == 0) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    (void)nverts; /* bounds are the caller's contract; gather trusts indices */
    return tri_scene_build_impl(vertices, ntris, opts, NULL, indices, err);
}

/* Batch build: build many independent scenes, parallelizing ACROSS scenes. This
 * is the efficient path for two-level (TLAS) builds with many small BLAS — the
 * intra-build parallel path only engages at >=4096 tris, so a fleet of small
 * prototype BLAS would otherwise build one-at-a-time. Each scene is built
 * single-threaded; the workers steal scenes one at a time (nchunks == n) so an
 * uneven mix of prototype sizes still balances. out_scenes[i] is the built
 * scene or NULL (empty input, i.e. vertices[i]==NULL or ntris[i]==0, or a build
 * failure); errs[i] (optional) receives the per-scene result. */
typedef struct lrt_batch_build_job {
    const float *const *verts;
    const size_t *ntris;
    const lrt_tri_build_options *opts;
    lrt_tri_scene **out;
    lrt_result *errs;
} lrt_batch_build_job;

static void lrt_batch_build_one(void *arg, unsigned chunk, uint32_t begin,
                                uint32_t end) {
    lrt_batch_build_job *j = (lrt_batch_build_job *)arg;
    uint32_t i;
    (void)chunk;
    for (i = begin; i < end; i++) {
        lrt_result e = LRT_RESULT_OK;
        lrt_tri_scene *s = NULL;
        if (j->verts[i] && j->ntris[i] > 0) {
            lrt_tri_build_options o;
            if (j->opts)
                o = *j->opts;
            else
                memset(&o, 0, sizeof(o));
            o.num_threads = 1u; /* parallelism is across scenes, not within */
            s = lrt_tri_scene_build(j->verts[i], j->ntris[i], &o, &e);
        }
        j->out[i] = s;
        if (j->errs) j->errs[i] = e;
    }
}

void lrt_tri_scene_build_batch(const float *const *vertices,
                               const size_t *ntris, size_t n,
                               const lrt_tri_build_options *opts,
                               lrt_tri_scene **out_scenes, lrt_result *errs) {
    size_t i;
    lrt_batch_build_job job;
    unsigned threads;
    if (!out_scenes) return;
    for (i = 0; i < n; i++) out_scenes[i] = NULL;
    if (!vertices || !ntris || n == 0) return;

    job.verts = vertices;
    job.ntris = ntris;
    job.opts = opts;
    job.out = out_scenes;
    job.errs = errs;
    threads = (opts && opts->num_threads) ? opts->num_threads : 1u;

#if LRT_TRI_HAS_THREADS
    if (threads > 1u && n > 1u && n <= 0xFFFFFFFFu) {
        /* One chunk per scene -> the worker loop steals scenes atomically. */
        tri_pfor_job pjob;
        thrd_t tids[TRI_PAR_MAX_THREADS];
        unsigned spawned = 0u, k, nw = threads;
        if (nw > TRI_PAR_MAX_THREADS) nw = TRI_PAR_MAX_THREADS;
        if ((size_t)nw > n) nw = (unsigned)n;
        pjob.fn = lrt_batch_build_one;
        pjob.arg = &job;
        pjob.n = (uint32_t)n;
        pjob.nchunks = (uint32_t)n;
        atomic_init(&pjob.next, 0u);
        for (k = 0; k + 1u < nw; k++) {
            if (thrd_create(&tids[k], tri_pfor_worker, &pjob) != thrd_success)
                break;
            spawned++;
        }
        tri_pfor_worker(&pjob); /* the calling thread participates */
        for (k = 0; k < spawned; k++) thrd_join(tids[k], NULL);
        return;
    }
#endif
    (void)threads;
    lrt_batch_build_one(&job, 0u, 0u, (uint32_t)n);
}

/* GPU-assisted build hook used by lightrt_c_vk.c (declared extern there; not in
 * the public header). Build a FAST (LBVH) triangle scene from caller-supplied
 * 30-bit Morton codes (morton[i] in [0, 2^30)) instead of encoding them on the
 * CPU. Given identical codes this is byte-identical to lrt_tri_scene_build()
 * with LRT_TRI_BUILD_FAST. layout must be BVH4 or BVH8. */
lrt_tri_scene *lrt_tri_scene_build_lbvh_morton(const float *vertices,
                                               size_t ntris,
                                               const uint32_t *morton,
                                               lrt_tri_layout layout,
                                               unsigned max_leaf_size,
                                               lrt_result *err) {
    if (!morton) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    memset(&o, 0, sizeof(o));
    o.quality = LRT_TRI_BUILD_FAST;
    o.layout = layout;
    o.max_leaf_size = max_leaf_size;
    o.num_threads = 1;
    return tri_scene_build_impl(vertices, ntris, &o, morton, NULL, err);
}

/* Release a memory-mapped scene's backing store. The mmap path is implemented
 * in Workstream E; defined here so lrt_tri_scene_free has one place to call. */
static void tri_scene_unmap(lrt_tri_scene *s) {
#if LRT_TRI_HAS_MMAP
    if (s->map_base && s->map_size) munmap(s->map_base, s->map_size);
#else
    free(s->map_base);
#endif
    s->map_base = NULL;
    s->map_size = 0;
}

void lrt_tri_scene_free(lrt_tri_scene *s) {
    if (!s) return;
    if (s->mem_mapped) {
        /* nodes/blocks alias the file mapping; release it, not them. */
        tri_scene_unmap(s);
    } else {
        tri_aligned_free(s->nodes4);
        tri_aligned_free(s->nodes8);
        tri_aligned_free(s->nodes8q);
        tri_aligned_free(s->nodes8q4);
        tri_aligned_free(s->nodes16);
        tri_aligned_free(s->blocks);
    }
    free(s->prim2slot); /* always heap, even for mmap'd scenes (NULL if absent) */
    free(s->owned_user);
    free(s->trim_loop_off);
    free(s->trim_pts);
    free(s->shade_cps);
    free(s->shade_dom);
    free(s->shade_slot);
    free(s->line_pts);
    free(s->line_start);
    free(s->line_rank);
    free(s->cubic_cps);
    free(s->cubic_first);
    free(s->cubic_rad);
    free(s->cubic_w);
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->wblk != (float *)s->blocks) free(s->wblk);
#endif
    free(s);
}

void lrt_tri_scene_memory(const lrt_tri_scene *s, size_t *nodes, size_t *blocks,
                          size_t *shading) {
    size_t n = 0, b = 0, d = 0;
    if (s) {
        if (!s->mem_mapped) {
            size_t node = s->nodes4    ? sizeof(lrt_bvh4_node)
                          : s->nodes8  ? sizeof(lrt_bvh8_node)
                          : s->nodes8q ? sizeof(lrt_bvh8q_node)
                          : s->nodes8q4 ? sizeof(lrt_bvh8q4_node)
                          : s->nodes16  ? sizeof(lrt_bvh16_node)
                                        : 0;
            n = (size_t)s->node_count * node;
            b = (size_t)s->block_count *
                (s->block_stride ? (size_t)s->block_stride
                                 : tri_block_size(s->layout == 4 ? 4 : 8));
        }
#ifdef LRT_TRI_WATERTIGHT_TRI
        if (s->wblk && s->wblk != (float *)s->blocks)
            b += (size_t)s->block_count * 10u * sizeof(float) *
                 (size_t)(s->layout == 4 ? 4 : s->layout == 16 ? 16 : 8);
#endif
        if (s->prim2slot) d += (size_t)s->original_ntris * sizeof(uint32_t);
        if (s->shade_cps)
            d += (size_t)s->shade_nprims * s->shade_stride * sizeof(float);
        if (s->shade_dom) d += (size_t)s->shade_nprims * 4u * sizeof(float);
        if (s->shade_slot) d += (size_t)s->shade_nprims * sizeof(uint32_t);
        if (s->line_pts)
            b += (size_t)s->line_npts * 4u * sizeof(float) +
                 tri_shared_words(s->line_npts) * sizeof(uint32_t) +
                 tri_shared_blocks(s->line_npts) * sizeof(uint32_t);
        if (s->cubic_cps) {
            const size_t nspans = s->shade_nprims / s->cubic_n;
            b += (size_t)s->cubic_npts * 4u * sizeof(float) +
                 nspans * sizeof(uint32_t) +
                 (s->cubic_rad ? nspans * 2u * sizeof(float) : 0u);
        }
    }
    if (nodes) *nodes = n;
    if (blocks) *blocks = b;
    if (shading) *shading = d;
}

int lrt_tri_intersect1(const lrt_tri_scene *s, const lrt_ray *ray, lrt_hit *hit) {
    if (!s || !ray) {
        if (hit) hit->prim_id = LRT_TRI_NO_HIT;
        return 0;
    }
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->prim_kind == TRI_PRIM_TRI && s->wblk && !TRI_WBLK_SIMD(s) && s->layout != 16 && s->qnode == 0)
        return tri_intersect_scalar(s, ray, hit); /* watertight leaf is scalar */
#endif
    if (s->prim_kind == TRI_PRIM_QTRI) {
#if LRT_TRI_HAS_SSE4
        return tri_qtri_intersect_bvh4(s, ray, hit);
#else
        return tri_qtri_intersect_scalar(s, ray, hit);
#endif
    }
    if (s->prim_kind == TRI_PRIM_QUAD || s->prim_kind == TRI_PRIM_TETRA ||
        s->prim_kind == TRI_PRIM_SDF || s->prim_kind == TRI_PRIM_BILINEAR ||
        s->prim_kind == TRI_PRIM_BEZPATCH || s->prim_kind == TRI_PRIM_RBEZPATCH ||
        s->prim_kind == TRI_PRIM_TRIMNURBS || s->prim_kind == TRI_PRIM_RIBBON ||
        s->prim_kind == TRI_PRIM_RFRIBBON ||
        s->prim_kind == TRI_PRIM_RIBBON3)
        return tri_intersect_scalar(s, ray, hit);
#if LRT_TRI_NEON_SHIM
    /* The round-linear curve leaf (Embree CSG port, blendv/movemask-heavy) is
     * measured slower as NEON than scalar on A64FX, so use the scalar path. */
    if (s->prim_kind == TRI_PRIM_RLCURVE || s->prim_kind == TRI_PRIM_CUBICSPAN ||
        s->prim_kind == TRI_PRIM_RLSHARED)
        return tri_intersect_scalar(s, ray, hit);
#endif
#if LRT_TRI_HAS_SSE4
    if (s->curve) return tri_curve_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_RLCURVE || s->prim_kind == TRI_PRIM_CUBICSPAN ||
        s->prim_kind == TRI_PRIM_RLSHARED)
        return tri_rlcurve_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_POINT)
        return tri_point_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_FLATCURVE)
        return tri_flatcurve_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_BEZCURVE)
        return tri_bezcurve_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_SPHERE)
        return tri_sphere_intersect_bvh4(s, ray, hit);
    if (s->prim_kind == TRI_PRIM_USER)
        return tri_user_intersect_bvh4(s, ray, hit);
#endif
#if LRT_TRI_HAS_AVX2
    if (s->layout == 8) {
        if (s->qnode == 2) return tri_intersect_bvh8q4_avx2(s, ray, hit);
        if (s->qnode == 1) return tri_intersect_bvh8qf8_avx2(s, ray, hit);
        return s->quantized ? tri_intersect_bvh8q_avx2(s, ray, hit)
                            : tri_intersect_bvh8_avx2(s, ray, hit);
    }
#endif
#if LRT_TRI_HAS_SSE4
    if (s->layout == 4) return tri_intersect_bvh4_sse(s, ray, hit);
#endif
#if LRT_TRI_HAS_SVE
    /* Plain-triangle BVH8 / BVH16 -> SVE. Quantized-node BVH8 (qnode/quantized)
     * has no SVE slab yet and falls through to scalar. */
    if (s->layout == 16 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        !s->quantized)
        return tri_intersect_bvh16_sve(s, ray, hit);
    if (s->layout == 8 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        s->quantized && s->qnode == 0)
        return tri_intersect_bvh8q_sve(s, ray, hit);
    if (s->layout == 8 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        !s->quantized)
        return tri_intersect_bvh8_sve(s, ray, hit);
#endif
    return tri_intersect_scalar(s, ray, hit);
}

/* ===== fp64 high-precision parametric-surface (Bézier/NURBS) intersection =====
 * For HPC visualization: an fp64 closest hit on bicubic Bézier / NURBS patches.
 * The coarse find (which patch + an approximate (u,v) seed) reuses the fp32
 * adaptive-subdivision intersector; the hit is then refined by an fp64 Newton on
 * (u,v,t) using the fp64 ray and the patch control points (promoted to double),
 * so t/u/v carry full fp64 resolution. The eval is scalar double: the fp32 SVE
 * Bernstein eval was already neutral (svaddv-bound), and fp64 halves the lane
 * count (16 CPs span two 8-lane vectors), so SVE does not help the fp64 eval —
 * the precision, not throughput, is the point here. */
static inline void tri_bez_cubic1_hp(double p0, double p1, double p2, double p3,
                                     double u, double *val, double *der) {
    double u1 = 1.0 - u;
    *val = u1 * u1 * u1 * p0 + 3.0 * u1 * u1 * u * p1 + 3.0 * u1 * u * u * p2 +
           u * u * u * p3;
    *der = 3.0 * (u1 * u1 * (p1 - p0) + 2.0 * u1 * u * (p2 - p1) +
                  u * u * (p3 - p2));
}
/* fp64 bicubic eval from fp32 control points (cp[48], point k=j*4+i). */
static inline void tri_bezpatch_eval_hp(const float cp[48], double u, double v,
                                        double S[3], double dSdu[3],
                                        double dSdv[3]) {
    for (int a = 0; a < 3; a++) {
        double R[4], dR[4];
        for (int j = 0; j < 4; j++)
            tri_bez_cubic1_hp(cp[(j * 4 + 0) * 3 + a], cp[(j * 4 + 1) * 3 + a],
                              cp[(j * 4 + 2) * 3 + a], cp[(j * 4 + 3) * 3 + a], u,
                              &R[j], &dR[j]);
        double sv, dsv, su, tmp;
        tri_bez_cubic1_hp(R[0], R[1], R[2], R[3], v, &sv, &dsv);
        tri_bez_cubic1_hp(dR[0], dR[1], dR[2], dR[3], v, &su, &tmp);
        S[a] = sv; dSdv[a] = dsv; dSdu[a] = su;
    }
}
/* fp64 rational bicubic eval from fp32 homogeneous control points (cp[64]). */
static inline void tri_rbezpatch_eval_hp(const float cp[64], double u, double v,
                                         double S[3], double dSdu[3],
                                         double dSdv[3]) {
    double N[4], Nu[4], Nv[4];
    for (int a = 0; a < 4; a++) {
        double R[4], dR[4];
        for (int j = 0; j < 4; j++)
            tri_bez_cubic1_hp(cp[(j * 4 + 0) * 4 + a], cp[(j * 4 + 1) * 4 + a],
                              cp[(j * 4 + 2) * 4 + a], cp[(j * 4 + 3) * 4 + a], u,
                              &R[j], &dR[j]);
        double sv, dsv, su, tmp;
        tri_bez_cubic1_hp(R[0], R[1], R[2], R[3], v, &sv, &dsv);
        tri_bez_cubic1_hp(dR[0], dR[1], dR[2], dR[3], v, &su, &tmp);
        N[a] = sv; Nv[a] = dsv; Nu[a] = su;
    }
    double w = N[3], iw = 1.0 / w, iw2 = iw * iw;
    for (int a = 0; a < 3; a++) {
        S[a] = N[a] * iw;
        dSdu[a] = (Nu[a] * w - N[a] * Nu[3]) * iw2;
        dSdv[a] = (Nv[a] * w - N[a] * Nv[3]) * iw2;
    }
}
static inline double tri_det3_hp(const double a[3], const double b[3],
                                 const double c[3]) {
    return a[0] * (b[1] * c[2] - b[2] * c[1]) -
           a[1] * (b[0] * c[2] - b[2] * c[0]) +
           a[2] * (b[0] * c[1] - b[1] * c[0]);
}
/* fp64 Newton on (u,v,t) for a bicubic patch; rational==1 uses the NURBS eval.
 * (u,v) are LOCAL [0,1]^2. Returns 1 + refined (t,u,v) on convergence. */
static int tri_patch_newton_hp(const float *cp, int rational, const double org[3],
                               const double dir[3], double u, double v, double t,
                               double tmin, double best, double *t_out,
                               double *u_out, double *v_out) {
    for (int it = 0; it < 10; it++) {
        double S[3], du[3], dv[3];
        if (rational) tri_rbezpatch_eval_hp(cp, u, v, S, du, dv);
        else tri_bezpatch_eval_hp(cp, u, v, S, du, dv);
        double R[3] = {S[0] - org[0] - t * dir[0], S[1] - org[1] - t * dir[1],
                       S[2] - org[2] - t * dir[2]};
        /* Converged on the residual of THIS (u,v,t), which is what is returned. (The
         * check used to follow the update and return the post-step point: an
         * ill-conditioned step from a small residual then produced a false hit
         * far off the surface; found by formal/tools/primhitcheck.c.) */
        double rr = sqrt(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
        double sl = sqrt(S[0] * S[0] + S[1] * S[1] + S[2] * S[2]);
        if (rr < 1e-12 * (1.0 + sl)) {
            double nd0[3] = {-dir[0], -dir[1], -dir[2]};
            double dt0 = tri_det3_hp(du, dv, nd0);
            if (!(dt0 > -1e-300 && dt0 < 1e-300)) {
                double iv = 1.0 / dt0;
                double un = u - tri_det3_hp(R, dv, nd0) * iv, vn = v - tri_det3_hp(du, R, nd0) * iv,
                       tn = t - tri_det3_hp(du, dv, R) * iv;
                double S2[3], du2[3], dv2[3];
                if (rational) tri_rbezpatch_eval_hp(cp, un, vn, S2, du2, dv2);
                else tri_bezpatch_eval_hp(cp, un, vn, S2, du2, dv2);
                double R2[3] = {S2[0] - org[0] - tn * dir[0], S2[1] - org[1] - tn * dir[1],
                                S2[2] - org[2] - tn * dir[2]};
                if (sqrt(R2[0] * R2[0] + R2[1] * R2[1] + R2[2] * R2[2]) < rr) {
                    u = un; v = vn; t = tn;
                }
            }
            if (u >= -1e-6 && u <= 1.0 + 1e-6 && v >= -1e-6 && v <= 1.0 + 1e-6 &&
                t >= tmin && t < best) {
                *t_out = t; *u_out = u; *v_out = v;
                return 1;
            }
            return 0;
        }
        double nd[3] = {-dir[0], -dir[1], -dir[2]};
        double det = tri_det3_hp(du, dv, nd);
        if (det > -1e-300 && det < 1e-300) return 0;
        double inv = 1.0 / det;
        u -= tri_det3_hp(R, dv, nd) * inv;
        v -= tri_det3_hp(du, R, nd) * inv;
        t -= tri_det3_hp(du, dv, R) * inv;
    }
    return 0;
}
/* fp64 patch closest hit: fp32 coarse find + fp64 Newton polish. */
static int tri_patch_intersect_hp(const lrt_tri_scene *s, const lrt_ray_hp *ray,
                                  lrt_hit_hp *hit) {
    lrt_ray r32;
    for (int k = 0; k < 3; k++) {
        r32.org[k] = (float)ray->org[k];
        r32.dir[k] = (float)ray->dir[k];
    }
    r32.tmin = (float)ray->tmin;
    r32.tmax = (float)ray->tmax;
    lrt_hit h32;
    if (!lrt_tri_intersect1(s, &r32, &h32)) {
        if (hit) hit->prim_id = LRT_TRI_NO_HIT;
        return 0;
    }
    double t = h32.t, u = h32.u, v = h32.v; /* fp32-cast fallback */
    uint32_t prim = h32.prim_id;
    int k = s->prim_kind;
    if (s->shade_cps && prim < s->shade_nprims &&
        (k == TRI_PRIM_BEZPATCH || k == TRI_PRIM_RBEZPATCH ||
         k == TRI_PRIM_TRIMNURBS)) {
        const float *cp = &s->shade_cps[(size_t)prim * s->shade_stride];
        double org[3] = {ray->org[0], ray->org[1], ray->org[2]};
        double dir[3] = {ray->dir[0], ray->dir[1], ray->dir[2]};
        double to, uo, vo;
        if (k == TRI_PRIM_BEZPATCH) {
            if (tri_patch_newton_hp(cp, 0, org, dir, u, v, t, ray->tmin,
                                    ray->tmax, &to, &uo, &vo)) {
                t = to; u = uo; v = vo;
            }
        } else { /* NURBS: (u,v) global -> local, refine, map back */
            const float *dom = &s->shade_dom[(size_t)prim * 4];
            double du = (double)dom[1] - dom[0], dv = (double)dom[3] - dom[2];
            double lu = du != 0.0 ? (u - dom[0]) / du : 0.0;
            double lv = dv != 0.0 ? (v - dom[2]) / dv : 0.0;
            lu = lu < 0.0 ? 0.0 : (lu > 1.0 ? 1.0 : lu);
            lv = lv < 0.0 ? 0.0 : (lv > 1.0 ? 1.0 : lv);
            if (tri_patch_newton_hp(cp, 1, org, dir, lu, lv, t, ray->tmin,
                                    ray->tmax, &to, &uo, &vo)) {
                t = to; u = dom[0] + uo * du; v = dom[2] + vo * dv;
            }
        }
    }
    if (hit) {
        hit->t = t; hit->u = u; hit->v = v; hit->prim_id = prim;
    }
    return 1;
}

int lrt_tri_intersect1_hp(const lrt_tri_scene *s, const lrt_ray_hp *ray,
                          lrt_hit_hp *hit) {
    if (!s || !ray) {
        if (hit) hit->prim_id = LRT_TRI_NO_HIT;
        return 0;
    }
    /* fp64 Bézier / NURBS surfaces: fp32 find + fp64 Newton polish. */
    if (s->prim_kind == TRI_PRIM_BEZPATCH || s->prim_kind == TRI_PRIM_RBEZPATCH ||
        s->prim_kind == TRI_PRIM_TRIMNURBS)
        return tri_patch_intersect_hp(s, ray, hit);
    /* Plain-triangle scenes (the fp64 leaf assumes the lrt_tri4/lrt_tri8 block
     * layout). Other prim_kinds report a miss. */
    if (s->prim_kind != TRI_PRIM_TRI || s->curve || s->quantized ||
        (s->layout != 4 && s->layout != 8)) {
        if (hit) hit->prim_id = LRT_TRI_NO_HIT;
        return 0;
    }
    return tri_intersect_hp(s, ray, hit);
}

int lrt_tri_occluded1(const lrt_tri_scene *s, const lrt_ray *ray) {
    if (!s || !ray) return 0;
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->prim_kind == TRI_PRIM_TRI && s->wblk && !TRI_WBLK_SIMD(s) && s->layout != 16 && s->qnode == 0)
        return tri_occluded_scalar(s, ray);
#endif
    if (s->prim_kind == TRI_PRIM_QTRI) {
#if LRT_TRI_HAS_SSE4
        return tri_qtri_occluded_bvh4(s, ray);
#else
        return tri_qtri_occluded_scalar(s, ray);
#endif
    }
    if (s->prim_kind == TRI_PRIM_QUAD || s->prim_kind == TRI_PRIM_TETRA ||
        s->prim_kind == TRI_PRIM_SDF || s->prim_kind == TRI_PRIM_BILINEAR ||
        s->prim_kind == TRI_PRIM_BEZPATCH || s->prim_kind == TRI_PRIM_RBEZPATCH ||
        s->prim_kind == TRI_PRIM_TRIMNURBS || s->prim_kind == TRI_PRIM_RIBBON ||
        s->prim_kind == TRI_PRIM_RFRIBBON ||
        s->prim_kind == TRI_PRIM_RIBBON3)
        return tri_occluded_scalar(s, ray);
#if LRT_TRI_NEON_SHIM
    if (s->prim_kind == TRI_PRIM_RLCURVE || s->prim_kind == TRI_PRIM_CUBICSPAN ||
        s->prim_kind == TRI_PRIM_RLSHARED) return tri_occluded_scalar(s, ray);
#endif
#if LRT_TRI_HAS_SSE4
    if (s->curve) return tri_curve_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_RLCURVE || s->prim_kind == TRI_PRIM_CUBICSPAN ||
        s->prim_kind == TRI_PRIM_RLSHARED)
        return tri_rlcurve_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_POINT)
        return tri_point_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_FLATCURVE)
        return tri_flatcurve_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_BEZCURVE)
        return tri_bezcurve_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_SPHERE) return tri_sphere_occluded_bvh4(s, ray);
    if (s->prim_kind == TRI_PRIM_USER) return tri_user_occluded_bvh4(s, ray);
#endif
#if LRT_TRI_HAS_AVX2
    if (s->layout == 8) {
        if (s->qnode == 2) return tri_occluded_bvh8q4_avx2(s, ray);
        if (s->qnode == 1) return tri_occluded_bvh8qf8_avx2(s, ray);
        return s->quantized ? tri_occluded_bvh8q_avx2(s, ray)
                            : tri_occluded_bvh8_avx2(s, ray);
    }
#endif
#if LRT_TRI_HAS_SSE4
    if (s->layout == 4) return tri_occluded_bvh4_sse(s, ray);
#endif
#if LRT_TRI_HAS_SVE
    if (s->layout == 16 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        !s->quantized)
        return tri_occluded_bvh16_sve(s, ray);
    if (s->layout == 8 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        s->quantized && s->qnode == 0)
        return tri_occluded_bvh8q_sve(s, ray);
    if (s->layout == 8 && s->prim_kind == TRI_PRIM_TRI && !s->curve &&
        !s->quantized)
        return tri_occluded_bvh8_sve(s, ray);
#endif
    return tri_occluded_scalar(s, ray);
}

/* Transpose 4 consecutive AoS rays into a SoA packet. */
static inline void tri_pack4(const lrt_ray *r, lrt_ray4 *p) {
    for (int k = 0; k < 4; k++) {
        p->orgx[k] = r[k].org[0]; p->orgy[k] = r[k].org[1]; p->orgz[k] = r[k].org[2];
        p->dirx[k] = r[k].dir[0]; p->diry[k] = r[k].dir[1]; p->dirz[k] = r[k].dir[2];
        p->tmin[k] = r[k].tmin; p->tmax[k] = r[k].tmax;
    }
}

void lrt_tri_intersect1N(const lrt_tri_scene *s, const lrt_ray *rays,
                         lrt_hit *hits, size_t n, lrt_tri_batch_hint hint) {
    if (!s || !rays || !hits) return;
    (void)hint; /* unused in scalar-only builds */
#ifdef LRT_TRI_EXACT_NEAREST
    /* The interleaved pipelines and ray packets prune by the running best and
     * do not implement the exact-nearest node rule; run the per-ray kernels. */
    for (size_t i = 0; i < n; i++) lrt_tri_intersect1(s, &rays[i], &hits[i]);
    return;
#endif
    /* The interleaved/packet pipelines are plain-triangle-only; every other
     * prim_kind (and qnode-quantized triangle nodes) must loop per ray. */
    if (s->prim_kind != TRI_PRIM_TRI || s->qnode != 0
#ifdef LRT_TRI_WATERTIGHT_TRI
        /* watertight: the interleaved pipeline pays off only for BVH4 closest
         * hit (measured, PLAN.md M17); otherwise the per-ray SIMD kernels */
        || (s->wblk && !(TRI_WBLK_SIMD(s) && s->layout == 4))
#endif
        ) {
        for (size_t i = 0; i < n; i++) lrt_tri_intersect1(s, &rays[i], &hits[i]);
        return;
    }
#if LRT_TRI_PACKET_SVE
    /* A64FX: coherent closest-hit via a 16-ray SVE packet (16 rays vs 1 box),
     * amortizing node/leaf fetches over the packet. Works for any plain-triangle
     * layout (BVH4/8/8q/16) via tri_node_load. Opt-in (-DLRT_TRI_SVE_PACKET):
     * not bit-identical to the single-ray kernel (ULP-t / tie prim_id). */
    if (hint == LRT_TRI_BATCH_COHERENT) {
        size_t i = 0;
        for (; i + 16 <= n; i += 16) tri_intersect16_sve(s, &rays[i], &hits[i], 16);
        if (i < n) tri_intersect16_sve(s, &rays[i], &hits[i], (int)(n - i));
        return;
    }
#endif
#if LRT_TRI_HAS_SSE4
    if (hint == LRT_TRI_BATCH_COHERENT && s->layout == 4) {
        /* Coherent closest-hit: the Ray4 packet amortizes node and leaf fetches
         * over the packet. Measured +20-30% over the per-ray kernel on primary
         * camera rays (~1.3-1.5x Embree on the mandelbulb). BVH4 only: the
         * packet kernel is SSE4, matching the BVH4 single-ray kernel bit for
         * bit (so results stay identical to looping intersect1); BVH8 packets
         * would use SSE4 while BVH8 single-ray uses AVX2, breaking that, for a
         * smaller win. Any-hit deliberately does NOT packetize - lockstep
         * traversal defeats per-ray early-out (see lrt_tri_occluded1N). */
        size_t i = 0;
        for (; i + 4 <= n; i += 4) {
            lrt_ray4 p;
            tri_pack4(&rays[i], &p);
            lrt_hit4 h;
            lrt_tri_intersect4(s, &p, &h);
            for (int k = 0; k < 4; k++) {
                hits[i + k].t = h.t[k];
                hits[i + k].u = h.u[k];
                hits[i + k].v = h.v[k];
                hits[i + k].prim_id = h.prim_id[k];
            }
        }
        for (; i < n; i++) lrt_tri_intersect1(s, &rays[i], &hits[i]);
        return;
    }
#endif
    /* Interleaved traversal pays off only when rays diverge (cache-cold
     * nodes); coherent batches run the plain per-ray kernel. */
#if LRT_TRI_HAS_AVX2
    if (s->layout == 8 && hint != LRT_TRI_BATCH_COHERENT) {
        tri_intersect1N_bvh8_avx2(s, rays, hits, n);
        return;
    }
#endif
#if LRT_TRI_HAS_SSE4
    if (s->layout == 4 && hint != LRT_TRI_BATCH_COHERENT) {
        tri_intersect1N_bvh4_sse(s, rays, hits, n);
        return;
    }
#endif
    for (size_t i = 0; i < n; i++) {
#if LRT_TRI_HAS_SSE4
        if (i + 1 < n) _mm_prefetch((const char *)&rays[i + 1], _MM_HINT_T0);
#endif
        lrt_tri_intersect1(s, &rays[i], &hits[i]);
    }
}

void lrt_tri_occluded1N(const lrt_tri_scene *s, const lrt_ray *rays,
                        uint8_t *occluded, size_t n, lrt_tri_batch_hint hint) {
    if (!s || !rays || !occluded) return;
    (void)hint; /* unused in scalar-only builds */
    /* Plain-triangle-only pipelines; loop per ray for every other prim_kind. */
    if (s->prim_kind != TRI_PRIM_TRI || s->qnode != 0
#ifdef LRT_TRI_WATERTIGHT_TRI
        || s->wblk /* watertight any-hit: per-ray SIMD kernels measured faster (M20) */
#endif
        ) {
        for (size_t i = 0; i < n; i++) {
            occluded[i] = (uint8_t)lrt_tri_occluded1(s, &rays[i]);
        }
        return;
    }
#if LRT_TRI_HAS_AVX2
    /* The interleaved any-hit pipeline wins only once the BVH is cache-cold:
     * measured crossover ~250k-500k triangles (bench_occ; per-ray is 11-14%
     * faster below it). Explicit LRT_TRI_BATCH_INCOHERENT always interleaves. */
    if (s->layout == 8 && hint != LRT_TRI_BATCH_COHERENT &&
        (hint == LRT_TRI_BATCH_INCOHERENT || s->original_ntris >= 300000u)) {
        tri_occluded1N_bvh8_avx2(s, rays, occluded, n);
        return;
    }
#endif
#if LRT_TRI_HAS_SSE4
    if (s->layout == 4 && hint != LRT_TRI_BATCH_COHERENT) {
        tri_occluded1N_bvh4_sse(s, rays, occluded, n);
        return;
    }
#endif
    for (size_t i = 0; i < n; i++) {
#if LRT_TRI_HAS_SSE4
        if (i + 1 < n) _mm_prefetch((const char *)&rays[i + 1], _MM_HINT_T0);
#endif
        occluded[i] = (uint8_t)lrt_tri_occluded1(s, &rays[i]);
    }
}

void lrt_tri_scene_stats(const lrt_tri_scene *s, lrt_tri_stats *out) {
    if (!out) return;
    if (!s) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = s->stats;
}

const char *lrt_tri_kernel_name(const lrt_tri_scene *s) {
    return s ? s->kernel_name : "none";
}

/* ------------------------------------------------------------------------- */
/* Spatial queries (triangle scenes): nearest point, kNN, region, multi-hit. */
/* ------------------------------------------------------------------------- */

/* Unified view of a wide node's child bounds + refs (quantized nodes decoded
 * into the caller's float[48] scratch). (tri_node_view declared above.) */
static inline void tri_node_load(const lrt_tri_scene *s, uint32_t node_ref,
                                 float *dec, tri_node_view *v) {
    if (s->layout == 4) {
        const lrt_bvh4_node *n = &s->nodes4[TRI_REF_NODE(node_ref)];
        v->lo_x = n->lo_x; v->lo_y = n->lo_y; v->lo_z = n->lo_z;
        v->hi_x = n->hi_x; v->hi_y = n->hi_y; v->hi_z = n->hi_z;
        v->child = n->child; v->n = (int)n->nchildren;
    } else if (s->quantized) {
        const lrt_bvh8q_node *n = &s->nodes8q[TRI_REF_NODE(node_ref)];
        tri_bvh8q_decode(n, dec, dec + 8, dec + 16, dec + 24, dec + 32,
                         dec + 40);
        v->lo_x = dec; v->lo_y = dec + 8; v->lo_z = dec + 16;
        v->hi_x = dec + 24; v->hi_y = dec + 32; v->hi_z = dec + 40;
        v->child = n->child; v->n = (int)n->nchildren;
    } else if (s->layout == 16) {
        const lrt_bvh16_node *n = &s->nodes16[TRI_REF_NODE(node_ref)];
        v->lo_x = n->lo_x; v->lo_y = n->lo_y; v->lo_z = n->lo_z;
        v->hi_x = n->hi_x; v->hi_y = n->hi_y; v->hi_z = n->hi_z;
        v->child = n->child; v->n = (int)n->nchildren;
    } else {
        const lrt_bvh8_node *n = &s->nodes8[TRI_REF_NODE(node_ref)];
        v->lo_x = n->lo_x; v->lo_y = n->lo_y; v->lo_z = n->lo_z;
        v->hi_x = n->hi_x; v->hi_y = n->hi_y; v->hi_z = n->hi_z;
        v->child = n->child; v->n = (int)n->nchildren;
    }
}

/* Squared distance from p to child slot i's AABB. */
static inline float tri_point_box_distsq(const tri_node_view *v, int i,
                                         const float p[3]) {
    float dx = p[0] < v->lo_x[i] ? v->lo_x[i] - p[0]
               : p[0] > v->hi_x[i] ? p[0] - v->hi_x[i] : 0.0f;
    float dy = p[1] < v->lo_y[i] ? v->lo_y[i] - p[1]
               : p[1] > v->hi_y[i] ? p[1] - v->hi_y[i] : 0.0f;
    float dz = p[2] < v->lo_z[i] ? v->lo_z[i] - p[2]
               : p[2] > v->hi_z[i] ? p[2] - v->hi_z[i] : 0.0f;
    return dx * dx + dy * dy + dz * dz;
}

/* Closest point q on triangle ABC to p; returns the squared distance. Ericson,
 * Real-Time Collision Detection. */
static float tri_point_tri_distsq(const float *A, const float *B,
                                  const float *C, const float p[3],
                                  float q[3]) {
    float ab[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]};
    float ac[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
    float ap[3] = {p[0] - A[0], p[1] - A[1], p[2] - A[2]};
    float d1 = ab[0] * ap[0] + ab[1] * ap[1] + ab[2] * ap[2];
    float d2 = ac[0] * ap[0] + ac[1] * ap[1] + ac[2] * ap[2];
    do {
        if (d1 <= 0.0f && d2 <= 0.0f) {
            q[0] = A[0]; q[1] = A[1]; q[2] = A[2];
            break;
        }
        float bp[3] = {p[0] - B[0], p[1] - B[1], p[2] - B[2]};
        float d3 = ab[0] * bp[0] + ab[1] * bp[1] + ab[2] * bp[2];
        float d4 = ac[0] * bp[0] + ac[1] * bp[1] + ac[2] * bp[2];
        if (d3 >= 0.0f && d4 <= d3) {
            q[0] = B[0]; q[1] = B[1]; q[2] = B[2];
            break;
        }
        float vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
            float vv = d1 / (d1 - d3);
            for (int a = 0; a < 3; a++) q[a] = A[a] + vv * ab[a];
            break;
        }
        float cp[3] = {p[0] - C[0], p[1] - C[1], p[2] - C[2]};
        float d5 = ab[0] * cp[0] + ab[1] * cp[1] + ab[2] * cp[2];
        float d6 = ac[0] * cp[0] + ac[1] * cp[1] + ac[2] * cp[2];
        if (d6 >= 0.0f && d5 <= d6) {
            q[0] = C[0]; q[1] = C[1]; q[2] = C[2];
            break;
        }
        float vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
            float ww = d2 / (d2 - d6);
            for (int a = 0; a < 3; a++) q[a] = A[a] + ww * ac[a];
            break;
        }
        float va = d3 * d6 - d5 * d4;
        if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
            float ww = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            for (int a = 0; a < 3; a++) q[a] = B[a] + ww * (C[a] - B[a]);
            break;
        }
        float denom = 1.0f / (va + vb + vc);
        float vv = vb * denom, ww = vc * denom;
        for (int a = 0; a < 3; a++) q[a] = A[a] + ab[a] * vv + ac[a] * ww;
    } while (0);
    float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
    return dx * dx + dy * dy + dz * dz;
}

/* Reconstruct triangle vertices from a leaf block lane (v0, v0+e1, v0+e2). */
static inline void tri_leaf_verts(const float *f, int bw, int lane, float A[3],
                                  float B[3], float C[3], int vf) {
    if (vf) { /* vertex-format block: exact vertices */
        for (int a = 0; a < 3; a++) {
            A[a] = f[a * bw + lane];
            B[a] = f[(3 + a) * bw + lane];
            C[a] = f[(6 + a) * bw + lane];
        }
        return;
    }
    for (int a = 0; a < 3; a++) {
        float v0 = f[a * bw + lane];
        A[a] = v0;
        B[a] = v0 + f[(3 + a) * bw + lane];
        C[a] = v0 + f[(6 + a) * bw + lane];
    }
}


static inline void tri_leaf_prim_aabb(const float *f, int bw, int lane,
                                      float lo[3], float hi[3], int vf) {
    if (vf) { /* exact vertices: their min/max is exact */
        float A[3], B[3], C[3];
        tri_leaf_verts(f, bw, lane, A, B, C, 1);
        for (int a = 0; a < 3; a++) {
            float mn = A[a] < B[a] ? A[a] : B[a], mx = A[a] > B[a] ? A[a] : B[a];
            lo[a] = mn < C[a] ? mn : C[a];
            hi[a] = mx > C[a] ? mx : C[a];
        }
        return;
    }
#ifdef LRT_TRI_LEAF_BOX_EXACT
    for (int a = 0; a < 3; a++) {
        float v0 = f[a * bw + lane];
        float bl, bh, cl, ch;
        tri_sum_bracket(v0, f[(3 + a) * bw + lane], &bl, &bh);
        tri_sum_bracket(v0, f[(6 + a) * bw + lane], &cl, &ch);
        float mn = v0 < bl ? v0 : bl;
        mn = mn < cl ? mn : cl;
        float mx = v0 > bh ? v0 : bh;
        mx = mx > ch ? mx : ch;
        lo[a] = mn;
        hi[a] = mx;
    }
#else
    float A[3], B[3], C[3];
    tri_leaf_verts(f, bw, lane, A, B, C, 0);
    for (int a = 0; a < 3; a++) {
        float mn = A[a] < B[a] ? A[a] : B[a];
        mn = mn < C[a] ? mn : C[a];
        float mx = A[a] > B[a] ? A[a] : B[a];
        mx = mx > C[a] ? mx : C[a];
        lo[a] = mn;
        hi[a] = mx;
    }
#endif
}

/* Distance-ordered DFS that maintains an ascending k-set of nearest primitives
 * in out[0..k). Returns the count; best_pt (optional) receives the closest
 * point of out[0]. */
static size_t tri_nearest_core(const lrt_tri_scene *s, const float p[3],
                               uint32_t k, lrt_knn_result *out,
                               float best_pt[3]) {
    const int width = s->layout;
    struct { uint32_t ref; float d; } stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].d = 0.0f;
    sp++;
    size_t cnt = 0;
    float kth = TRI_INF_F * TRI_INF_F;
    while (sp > 0) {
        uint32_t ref = stack[sp - 1].ref;
        float bd = stack[sp - 1].d;
        sp--;
        if (cnt == k && bd >= kth) continue;
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float A[3], B[3], C[3], q[3];
                    tri_leaf_verts(f, width, lane, A, B, C, tri_vfmt(s));
                    float dsq = tri_point_tri_distsq(A, B, C, p, q);
                    if (cnt < k || dsq < kth) {
                        uint32_t pid = ids[lane];
                        int dup = 0;
                        for (size_t m = 0; m < cnt; m++)
                            if (out[m].prim_id == pid) {
                                dup = 1;
                                break;
                            }
                        if (dup) continue;
                        size_t pos;
                        if (cnt < k) {
                            pos = cnt;
                            cnt++;
                        } else {
                            pos = k - 1;
                        }
                        while (pos > 0 && out[pos - 1].dist_sq > dsq) {
                            out[pos] = out[pos - 1];
                            pos--;
                        }
                        out[pos].dist_sq = dsq;
                        out[pos].prim_id = pid;
                        if (pos == 0 && best_pt) {
                            best_pt[0] = q[0];
                            best_pt[1] = q[1];
                            best_pt[2] = q[2];
                        }
                        kth = cnt == k ? out[k - 1].dist_sq : TRI_INF_F * TRI_INF_F;
                    }
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        uint32_t cref[8];
        float cd[8];
        int m = 0;
        for (int i = 0; i < nv.n; i++) {
            float d = tri_point_box_distsq(&nv, i, p);
            if (cnt < k || d < kth) {
                int j = m++;
                while (j > 0 && cd[j - 1] < d) {
                    cd[j] = cd[j - 1];
                    cref[j] = cref[j - 1];
                    j--;
                }
                cd[j] = d;
                cref[j] = nv.child[i];
            }
        }
        if (sp + m > TRI_STACK_SIZE) m = TRI_STACK_SIZE - sp;
        for (int i = 0; i < m; i++) {
            stack[sp].ref = cref[i];
            stack[sp].d = cd[i];
            sp++;
        }
    }
    return cnt;
}

int lrt_tri_closest_point(const lrt_tri_scene *s, const float p[3],
                          lrt_point_hit *out) {
    if (!s || !p || s->prim_kind != TRI_PRIM_TRI) return 0;
    lrt_knn_result one;
    float q[3] = {0, 0, 0};
    if (tri_nearest_core(s, p, 1, &one, q) == 0) return 0;
    if (out) {
        out->dist_sq = one.dist_sq;
        out->prim_id = one.prim_id;
        out->point[0] = q[0];
        out->point[1] = q[1];
        out->point[2] = q[2];
    }
    return 1;
}

size_t lrt_tri_knn(const lrt_tri_scene *s, const float p[3], uint32_t k,
                   lrt_knn_result *out, size_t cap) {
    if (!s || !p || !out || cap == 0 || k == 0 || s->prim_kind != TRI_PRIM_TRI)
        return 0;
    if ((size_t)k > cap) k = (uint32_t)cap;
    return tri_nearest_core(s, p, k, out, NULL);
}

/* Region descriptor for the AABB / sphere / frustum collectors. */
typedef struct tri_region {
    int type; /* 0 = aabb, 1 = sphere, 2 = frustum */
    float lo[3], hi[3];
    float c[3], r2;
    const lrt_frustum *fr;
} tri_region;

/* True if the box [blo, bhi] is (potentially) inside the region. */
static inline int tri_region_test_box(const tri_region *rg, const float blo[3],
                                      const float bhi[3]) {
    if (rg->type == 0) {
        return blo[0] <= rg->hi[0] && bhi[0] >= rg->lo[0] &&
               blo[1] <= rg->hi[1] && bhi[1] >= rg->lo[1] &&
               blo[2] <= rg->hi[2] && bhi[2] >= rg->lo[2];
    }
    if (rg->type == 1) {
        float dsq = 0.0f;
        for (int a = 0; a < 3; a++) {
            float v = rg->c[a];
            float cl = v < blo[a] ? blo[a] : (v > bhi[a] ? bhi[a] : v);
            float d = v - cl;
            dsq += d * d;
        }
        return dsq <= rg->r2;
    }
    /* frustum: cull only if the p-vertex is outside some plane */
    for (int pl = 0; pl < 6; pl++) {
        const float *P = rg->fr->planes[pl];
        float px = P[0] >= 0.0f ? bhi[0] : blo[0];
        float py = P[1] >= 0.0f ? bhi[1] : blo[1];
        float pz = P[2] >= 0.0f ? bhi[2] : blo[2];
        if (P[0] * px + P[1] * py + P[2] * pz + P[3] < 0.0f) return 0;
    }
    return 1;
}

static size_t tri_query_region(const lrt_tri_scene *s, const tri_region *rg,
                               uint32_t *out, size_t cap) {
    if (!s || !out || cap == 0 || s->prim_kind != TRI_PRIM_TRI) return 0;
    const int width = s->layout;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    size_t cnt = 0;
    while (sp > 0 && cnt < cap) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk && cnt < cap; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width && cnt < cap; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float blo[3], bhi[3];
                    tri_leaf_prim_aabb(f, width, lane, blo, bhi, tri_vfmt(s));
                    if (tri_region_test_box(rg, blo, bhi)) out[cnt++] = ids[lane];
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        for (int i = 0; i < nv.n && sp < TRI_STACK_SIZE; i++) {
            float blo[3] = {nv.lo_x[i], nv.lo_y[i], nv.lo_z[i]};
            float bhi[3] = {nv.hi_x[i], nv.hi_y[i], nv.hi_z[i]};
            if (tri_region_test_box(rg, blo, bhi)) stack[sp++] = nv.child[i];
        }
    }
    return cnt;
}

size_t lrt_tri_query_aabb(const lrt_tri_scene *s, const float lo[3],
                          const float hi[3], uint32_t *out, size_t cap) {
    if (!lo || !hi) return 0;
    /* Validate: lo[a] <= hi[a] for each axis. Inverted bounds return empty. */
    {
        int valid = 1;
        int a;
        for (a = 0; a < 3; a++) {
            if (lo[a] > hi[a]) { valid = 0; break; }
        }
        if (!valid) return 0;
    }
    tri_region rg;
    memset(&rg, 0, sizeof(rg));
    rg.type = 0;
    for (int a = 0; a < 3; a++) {
        rg.lo[a] = lo[a];
        rg.hi[a] = hi[a];
    }
    return tri_query_region(s, &rg, out, cap);
}

size_t lrt_tri_query_sphere(const lrt_tri_scene *s, const float center[3],
                            float radius, uint32_t *out, size_t cap) {
    if (!center) return 0;
    tri_region rg;
    memset(&rg, 0, sizeof(rg));
    rg.type = 1;
    for (int a = 0; a < 3; a++) rg.c[a] = center[a];
    rg.r2 = radius * radius;
    return tri_query_region(s, &rg, out, cap);
}

void lrt_frustum_from_matrix(const float m[16], lrt_frustum *out) {
    if (!m || !out) return;
    /* Row-major m, clip = m * [x y z 1]^T, GL z in [-1,1]. Gribb-Hartmann:
     * left/right = row3 +/- row0, bottom/top = row3 +/- row1,
     * near/far = row3 +/- row2. Plane normals point inward (n.p + d >= 0). */
    for (int i = 0; i < 6; i++) {
        int row = i >> 1;
        int add = (i & 1) == 0;
        float *pl = out->planes[i];
        for (int c = 0; c < 4; c++) {
            float w = m[3 * 4 + c];
            float a = m[row * 4 + c];
            pl[c] = add ? (w + a) : (w - a);
        }
        float nl = sqrtf(pl[0] * pl[0] + pl[1] * pl[1] + pl[2] * pl[2]);
        if (nl > 0.0f)
            for (int c = 0; c < 4; c++) pl[c] /= nl;
    }
}

size_t lrt_tri_query_frustum(const lrt_tri_scene *s, const lrt_frustum *f,
                             uint32_t *out, size_t cap) {
    if (!f) return 0;
    tri_region rg;
    memset(&rg, 0, sizeof(rg));
    rg.type = 2;
    rg.fr = f;
    return tri_query_region(s, &rg, out, cap);
}

static size_t tri_intersect_n_impl(const lrt_tri_scene *s, const lrt_ray *ray,
                                   lrt_hit *out, size_t max_hits, int windowed,
                                   float rel_window, float min_window) {
    if (!s || !ray || !out || max_hits == 0 || s->prim_kind != TRI_PRIM_TRI)
        return 0;
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    const int width = s->layout;
    size_t cnt = 0;
    float prune_t = ray->tmax;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= prune_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(e.ref), nblk = TRI_REF_NBLOCKS(e.ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float t, u, v;
                    if (!tri_isect_lane_s(s, f, width, lane, &rc, prune_t, &t, &u, &v))
                        continue;
                    uint32_t pid = ids[lane];
                    int dup = 0;
                    for (size_t mm = 0; mm < cnt; mm++)
                        if (out[mm].prim_id == pid) {
                            dup = 1;
                            break;
                        }
                    if (dup) continue;
                    size_t pos;
                    if (cnt < max_hits) {
                        pos = cnt;
                        cnt++;
                    } else {
                        if (t >= out[max_hits - 1].t) continue;
                        pos = max_hits - 1;
                    }
                    while (pos > 0 && out[pos - 1].t > t) {
                        out[pos] = out[pos - 1];
                        pos--;
                    }
                    out[pos].t = t;
                    out[pos].u = u;
                    out[pos].v = v;
                    out[pos].prim_id = pid;
                    if (cnt == max_hits) prune_t = out[max_hits - 1].t;
                    if (windowed && pos == 0) {
                        /* New closest hit: only hits up to its window are
                         * wanted. Prune the traversal a margin past the limit:
                         * a box's entry distance can round a few ULPs beyond
                         * the hit t of a triangle on its face, so pruning at
                         * the limit itself could skip a closer hit. The list
                         * is cut at the exact limit on return. */
                        const float w0 = fabsf(t) * rel_window;
                        const float limit = t + (w0 < min_window ? min_window : w0);
                        const float cap = limit + fabsf(limit) * 1.0e-5f + 1.0e-6f;
                        if (cap < prune_t) prune_t = cap;
                        while (cnt > 0 && out[cnt - 1].t >= prune_t) cnt--;
                    }
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, e.ref, dec, &nv);
        uint32_t cref[8];
        float cd[8];
        int m = 0;
#if LRT_TRI_HAS_SSE4
        if (width == 4) {
            /* tri_slab_scalar for the 4 children at once: the same operations
             * per lane (minps/maxps are a<b?a:b / a>b?a:b, as tri_minf/maxf),
             * so tnear and the accept test are bit-identical. That includes
             * SLAB_ROBUST (sinv, NaN-dropping operand order) and SLAB_INFLATE
             * (tfar * K): without them this walk culled boxes the scalar walk
             * keeps, and missed hits the scalar kernel finds. */
            const __m128 ox = _mm_set1_ps(rc.org[0]), oy = _mm_set1_ps(rc.org[1]),
                         oz = _mm_set1_ps(rc.org[2]);
#ifdef LRT_TRI_SLAB_ROBUST
            const __m128 ix = _mm_set1_ps(rc.sinv[0]), iy = _mm_set1_ps(rc.sinv[1]),
                         iz = _mm_set1_ps(rc.sinv[2]);
#else
            const __m128 ix = _mm_set1_ps(rc.invd[0]), iy = _mm_set1_ps(rc.invd[1]),
                         iz = _mm_set1_ps(rc.invd[2]);
#endif
            const __m128 tlx = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.lo_x), ox), ix);
            const __m128 thx = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.hi_x), ox), ix);
            const __m128 tly = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.lo_y), oy), iy);
            const __m128 thy = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.hi_y), oy), iy);
            const __m128 tlz = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.lo_z), oz), iz);
            const __m128 thz = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nv.hi_z), oz), iz);
            const __m128 tnear = _mm_max_ps(
                _mm_max_ps(TRI_SLAB_TN_PS(tlx, thx), TRI_SLAB_TN_PS(tly, thy)),
                _mm_max_ps(TRI_SLAB_TN_PS(tlz, thz), _mm_set1_ps(rc.tmin)));
            __m128 tfar = _mm_min_ps(
                _mm_min_ps(_mm_max_ps(tlx, thx), _mm_max_ps(tly, thy)),
                _mm_min_ps(_mm_max_ps(tlz, thz), _mm_set1_ps(prune_t)));
#ifdef LRT_TRI_SLAB_INFLATE
            tfar = _mm_mul_ps(tfar, _mm_set1_ps(TRI_SLAB_K));
#endif
            int mask = _mm_movemask_ps(_mm_cmple_ps(tnear, tfar)) & ((1 << nv.n) - 1);
            float tn[4];
            _mm_storeu_ps(tn, tnear);
            for (int i = 0; i < nv.n; i++) {
                if (!(mask & (1 << i))) continue;
                int j = m++;
                while (j > 0 && cd[j - 1] < tn[i]) {
                    cd[j] = cd[j - 1];
                    cref[j] = cref[j - 1];
                    j--;
                }
                cd[j] = tn[i];
                cref[j] = nv.child[i];
            }
        } else
#endif
        for (int i = 0; i < nv.n; i++) {
            float tnear;
            if (tri_slab_scalar(nv.lo_x, nv.lo_y, nv.lo_z, nv.hi_x, nv.hi_y,
                                nv.hi_z, i, &rc, prune_t, &tnear)) {
                int j = m++;
                while (j > 0 && cd[j - 1] < tnear) {
                    cd[j] = cd[j - 1];
                    cref[j] = cref[j - 1];
                    j--;
                }
                cd[j] = tnear;
                cref[j] = nv.child[i];
            }
        }
        if (sp + m > TRI_STACK_SIZE) m = TRI_STACK_SIZE - sp;
        for (int i = 0; i < m; i++) {
            stack[sp].ref = cref[i];
            stack[sp].tnear = cd[i];
            sp++;
        }
    }
    return cnt;
}

/* ---- Curve coverage of a ray footprint ------------------------------------
 * After "Distance aware ray tracing for curves" (Nakamaru, Matsuoka, Fujita,
 * SIGGRAPH 2012 posters): the ray has a width, and a curve closer than that
 * width covers part of it. The footprint is a square of half size R centred on
 * the ray, turned along the segment. Across the segment the covered part is
 * the poster's
 *     (min((d + w) / R, 1) -+ min(|d - w| / R, 1)) / 2,
 * along it the part of [-R, R] the segment spans, so the segments of a strand
 * add up without counting a joint twice. That sum leaves a notch outside each
 * bend, which shows only on curves wider than the footprint; those use the
 * distance to the nearest point of the strand instead (`near`). */
typedef struct tri_cover_rec {
    float t, u;
    float strip, near_cov, dist, wide;
    uint32_t prim;  /* leaf numbering: consecutive along a strand */
    uint32_t start; /* first segment of its strand */
} tri_cover_rec;

#define TRI_COVER_MAX 512u

static inline float tri_cover_across(float d, float w, float R) {
    const float d0 = d - w, d1 = d + w;
    const float a = tri_minf(d1 / R, 1.0f);
    return 0.5f * (d0 >= 0.0f ? a - tri_minf(d0 / R, 1.0f) : a + tri_minf(-d0 / R, 1.0f));
}

/* q0/q1: xyz radius. Returns 0 when the segment covers nothing in [tmin, tmax). */
static int tri_cover_segment(const tri_cubic_ray *cr, float r0, float dr, float rmax, float tmin,
                             float tmax, const float *q0, const float *q1,
                             int first, int last, tri_cover_rec *o) {
    float a[3], b[3];
    for (int k = 0; k < 3; k++) {
        const float *ax = k == 0 ? cr->u : k == 1 ? cr->v : cr->w;
        a[k] = (q0[0] - cr->org[0]) * ax[0] + (q0[1] - cr->org[1]) * ax[1] +
               (q0[2] - cr->org[2]) * ax[2];
        b[k] = (q1[0] - cr->org[0]) * ax[0] + (q1[1] - cr->org[1]) * ax[1] +
               (q1[2] - cr->org[2]) * ax[2];
    }
    const float ex = b[0] - a[0], ey = b[1] - a[1];
    const float len2 = ex * ex + ey * ey, len = sqrtf(len2);
    /* the point of the segment nearest to the ray, seen along it */
    float u = len2 > 0.0f ? -(a[0] * ex + a[1] * ey) / len2 : 0.0f;
    u = u > 0.0f ? (u < 1.0f ? u : 1.0f) : 0.0f;
    const float t = a[2] + u * (b[2] - a[2]);
    const float w = q0[3] + u * (q1[3] - q0[3]);
    if (!(t >= tmin && t < tmax)) return 0;
    const float R = tri_minf(r0 + dr * t, rmax);
    if (!(R > 0.0f)) return 0;
    const float px = a[0] + u * ex, py = a[1] + u * ey;
    const float dist = sqrtf(px * px + py * py);
    o->near_cov = tri_cover_across(dist, w, R);
    float lo, hi, d;
    if (len > 1e-6f * R) {
        const float rl = 1.0f / len;
        d = fabsf(a[0] * ey - a[1] * ex) * rl;
        lo = (a[0] * ex + a[1] * ey) * rl;
        hi = lo + len;
    } else { /* seen end on */
        d = 0.0f;
        lo = -dist;
        hi = lo;
    }
    /* A round end adds a half disc, here as a strip of the same area. */
    if (first) lo -= 0.785398163f * q0[3];
    if (last) hi += 0.785398163f * q1[3];
    lo = tri_maxf(lo, -R);
    hi = tri_minf(hi, R);
    o->strip = hi > lo ? tri_cover_across(d, w, R) * (hi - lo) / (2.0f * R) : 0.0f;
    /* 0: narrower than the footprint, 1: at least twice as wide */
    const float k = w / R - 1.0f;
    o->wide = k > 0.0f ? (k < 1.0f ? k : 1.0f) : 0.0f;
    if (!(o->strip > 0.0f) && !(o->wide * o->near_cov > 0.0f)) return 0;
    o->t = t;
    o->u = u;
    o->dist = dist;
    o->start = (uint32_t)first;
    return 1;
}

static int tri_cover_by_prim(const void *a, const void *b) {
    const tri_cover_rec *x = (const tri_cover_rec *)a, *y = (const tri_cover_rec *)b;
    return x->prim < y->prim ? -1 : x->prim > y->prim;
}
static int tri_cover_by_t(const void *a, const void *b) {
    const lrt_curve_cover *x = (const lrt_curve_cover *)a, *y = (const lrt_curve_cover *)b;
    if (x->t != y->t) return x->t < y->t ? -1 : 1;
    return x->prim_id < y->prim_id ? -1 : x->prim_id > y->prim_id;
}

/* Joins neighbouring segments of a strand into layers sorted by t. */
static uint32_t tri_cover_layers(tri_cover_rec *rec, uint32_t n, lrt_curve_cover *out) {
    uint32_t m = 0;
    qsort(rec, n, sizeof(*rec), tri_cover_by_prim);
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i, best = i;
        float strip = 0.0f, near_cov = 0.0f;
        do {
            strip += rec[j].strip;
            near_cov = tri_maxf(near_cov, rec[j].near_cov);
            if (rec[j].dist < rec[best].dist) best = j;
            j++;
        } while (j < n && rec[j].prim == rec[j - 1u].prim + 1u && !rec[j].start);
        const float k = rec[best].wide;
        const float c = tri_minf(strip, 1.0f) * (1.0f - k) + near_cov * k;
        if (c > 0.0f) {
            out[m].t = rec[best].t;
            out[m].u = rec[best].u;
            out[m].coverage = tri_minf(c, 1.0f);
            out[m].prim_id = rec[best].prim;
            m++;
        }
        i = j;
    }
    qsort(out, m, sizeof(*out), tri_cover_by_t);
    return m;
}

/* The distance at which the layers let through no more than `through`. */
static float tri_cover_cut(const lrt_curve_cover *l, uint32_t n, float through, float tmax) {
    float left = 1.0f;
    for (uint32_t i = 0; i < n; i++) {
        left *= 1.0f - l[i].coverage;
        if (left <= through) return l[i].t;
    }
    return tmax;
}

size_t lrt_tri_curve_cover(const lrt_tri_scene *s, const lrt_ray *ray,
                           float radius, float spread, float max_radius,
                           float opaque, lrt_curve_cover *out, size_t max_out) {
    if (!s || !ray || !out || max_out == 0 || !(radius >= 0.0f) || !(spread >= 0.0f) ||
        !(radius + spread > 0.0f) || s->layout != 4 || !s->nodes4 ||
        (s->prim_kind != TRI_PRIM_RLCURVE && s->prim_kind != TRI_PRIM_RLSHARED &&
         s->prim_kind != TRI_PRIM_CUBICSPAN))
        return 0;
    const float dd = ray->dir[0] * ray->dir[0] + ray->dir[1] * ray->dir[1] +
                     ray->dir[2] * ray->dir[2];
    if (!(dd > 0.0f)) return 0;
    const float rcp_len = 1.0f / sqrtf(dd), through = 1.0f - opaque;
    const float rmax = max_radius > 0.0f ? max_radius : TRI_INF_F;
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    tri_cubic_ray cr;
    tri_cubic_ray_setup(&rc, &cr);

    tri_cover_rec rec[TRI_COVER_MAX];
    lrt_curve_cover layer[TRI_COVER_MAX];
    uint32_t n = 0, check = 16u;
    float cut = ray->tmax;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = s->root;
    stack[sp++].tnear = ray->tmin;
    while (sp > 0) {
        const tri_stack_entry e = stack[--sp];
        if (e.tnear > cut) continue;
        if (!TRI_REF_IS_LEAF(e.ref)) {
            const lrt_bvh4_node *nd = &s->nodes4[TRI_REF_NODE(e.ref)];
            uint32_t ref[4];
            float tn[4];
            int m = 0;
            /* No point of a box is further away than its farthest corner; the
             * corner of the square footprint is sqrt(2) R from the ray. */
            float near_t[4];
            uint32_t hits = 0;
#if LRT_TRI_HAS_SSE4
            {
                const __m128 sign = _mm_set1_ps(-0.0f);
                const float *lo[3] = {nd->lo_x, nd->lo_y, nd->lo_z};
                const float *hi[3] = {nd->hi_x, nd->hi_y, nd->hi_z};
                __m128 l[3], h[3], far2 = _mm_setzero_ps();
                for (int a = 0; a < 3; a++) {
                    const __m128 o = _mm_set1_ps(rc.org[a]);
                    l[a] = _mm_sub_ps(_mm_loadu_ps(lo[a]), o);
                    h[a] = _mm_sub_ps(_mm_loadu_ps(hi[a]), o);
                    const __m128 f = _mm_max_ps(_mm_andnot_ps(sign, l[a]), _mm_andnot_ps(sign, h[a]));
                    far2 = _mm_add_ps(far2, _mm_mul_ps(f, f));
                }
                const __m128 grow = _mm_mul_ps(
                    _mm_set1_ps(1.4143f),
                    _mm_min_ps(_mm_add_ps(_mm_set1_ps(radius),
                                          _mm_mul_ps(_mm_set1_ps(spread * rcp_len), _mm_sqrt_ps(far2))),
                               _mm_set1_ps(rmax)));
                __m128 t0 = _mm_set1_ps(rc.tmin), t1 = _mm_set1_ps(cut);
                for (int a = 0; a < 3; a++) {
                    const __m128 inv = _mm_set1_ps(rc.invd[a]);
                    const __m128 x = _mm_mul_ps(_mm_sub_ps(l[a], grow), inv);
                    const __m128 y = _mm_mul_ps(_mm_add_ps(h[a], grow), inv);
                    t0 = _mm_max_ps(t0, _mm_min_ps(x, y));
                    t1 = _mm_min_ps(t1, _mm_max_ps(x, y));
                }
                _mm_storeu_ps(near_t, t0);
                hits = (uint32_t)_mm_movemask_ps(
                           _mm_cmple_ps(t0, _mm_mul_ps(t1, _mm_set1_ps(1.000001f)))) &
                       ((1u << nd->nchildren) - 1u);
            }
#else
            for (uint32_t i = 0; i < nd->nchildren; i++) {
                const float l[3] = {nd->lo_x[i] - rc.org[0], nd->lo_y[i] - rc.org[1],
                                    nd->lo_z[i] - rc.org[2]};
                const float h[3] = {nd->hi_x[i] - rc.org[0], nd->hi_y[i] - rc.org[1],
                                    nd->hi_z[i] - rc.org[2]};
                float far2 = 0.0f;
                for (int a = 0; a < 3; a++) {
                    const float f = tri_maxf(fabsf(l[a]), fabsf(h[a]));
                    far2 += f * f;
                }
                const float grow = 1.4143f * tri_minf(radius + spread * rcp_len * sqrtf(far2), rmax);
                float t0 = rc.tmin, t1 = cut;
                for (int a = 0; a < 3; a++) {
                    const float x = (l[a] - grow) * rc.invd[a], y = (h[a] + grow) * rc.invd[a];
                    t0 = tri_maxf(t0, tri_minf(x, y));
                    t1 = tri_minf(t1, tri_maxf(x, y));
                }
                near_t[i] = t0;
                hits |= (uint32_t)(t0 <= t1 * 1.000001f) << i;
            }
#endif
            for (; hits; hits &= hits - 1u) {
                const uint32_t i = (uint32_t)lrt_ctz(hits);
                int j = m++;
                while (j > 0 && tn[j - 1] < near_t[i]) {
                    tn[j] = tn[j - 1];
                    ref[j] = ref[j - 1];
                    j--;
                }
                tn[j] = near_t[i];
                ref[j] = nd->child[i];
            }
            if (sp + m > TRI_STACK_SIZE) return 0; /* cannot happen: depth-capped */
            for (int i = 0; i < m; i++) {
                stack[sp].ref = ref[i];
                stack[sp++].tnear = tn[i];
            }
            continue;
        }
        const uint32_t blk0 = TRI_REF_BLOCK(e.ref), lanes = TRI_REF_NBLOCKS(e.ref) * 4u;
        for (uint32_t i = 0; i < lanes; i++) {
            uint32_t segs = 1u, id;
            const lrt_rlc4 *blk = NULL;
            tri_cubic_view cv;
            if (s->prim_kind == TRI_PRIM_RLCURVE) {
                blk = (const lrt_rlc4 *)s->blocks + blk0 + i / 4u;
                id = blk->prim[i & 3u];
            } else {
                id = ((const uint32_t *)s->blocks)[(size_t)blk0 * 4u + i];
            }
            if (id == LRT_TRI_NO_HIT) continue;
            if (s->prim_kind == TRI_PRIM_CUBICSPAN) {
                const float *c = &s->cubic_cps[(size_t)(s->cubic_first[id] & TRI_CUBIC_CP_MASK) * 4u];
                float far2 = 0.0f;
                for (int k = 0; k < 4; k++) {
                    const float x = c[k * 4] - rc.org[0], y = c[k * 4 + 1] - rc.org[1],
                                z = c[k * 4 + 2] - rc.org[2];
                    far2 = tri_maxf(far2, x * x + y * y + z * z);
                }
                /* 1.25: Catmull-Rom leaves the hull by up to 1/8 of its size */
                if (!tri_cubic_view_span(s, id, &cr, rc.tmin, cut,
                                         1.4143f * tri_minf(radius + 1.25f * spread * sqrtf(far2) * rcp_len, rmax),
                                         &cv))
                    continue;
                segs = s->cubic_n;
            }
            for (uint32_t g = 0; g < segs; g += TRI_CUBIC_GROUP) {
                uint32_t mask = blk || s->line_pts ? 1u : tri_cubic_reach(&cv, segs, g);
                for (; mask; mask &= mask - 1u) {
                    const uint32_t k = g + (uint32_t)lrt_ctz(mask);
                    float q0[4], q1[4];
                    int first, last;
                    uint32_t prim = id;
                    if (blk) {
                        const uint32_t l = i & 3u;
                        q0[0] = blk->p0x[l]; q0[1] = blk->p0y[l];
                        q0[2] = blk->p0z[l]; q0[3] = blk->r0[l];
                        q1[0] = blk->p1x[l]; q1[1] = blk->p1y[l];
                        q1[2] = blk->p1z[l]; q1[3] = blk->r1[l];
                        first = !(blk->pLx[l] < TRI_INF_F);
                        last = !(blk->pRx[l] < TRI_INF_F);
                    } else if (s->line_pts) {
                        memcpy(q0, &s->line_pts[(size_t)id * 4u], sizeof(q0));
                        memcpy(q1, &s->line_pts[(size_t)id * 4u + 4u], sizeof(q1));
                        first = tri_shared_starts(s, id);
                        last = id + 2u >= s->line_npts || tri_shared_starts(s, id + 2u);
                    } else {
                        tri_cubic_point(s, id, k, q0);
                        tri_cubic_point(s, id, k + 1u, q1);
                        first = k == 0u && (s->cubic_first[id] & TRI_CUBIC_START);
                        last = k + 1u == segs && (s->cubic_first[id] & TRI_CUBIC_END);
                        prim = id * segs + k;
                    }
                    if (n == TRI_COVER_MAX) {
                        /* Keep the nearest half; nothing behind it counts. */
                        for (uint32_t a = 1; a < n; a++) {
                            const tri_cover_rec x = rec[a];
                            uint32_t b = a;
                            for (; b > 0 && rec[b - 1u].t > x.t; b--) rec[b] = rec[b - 1u];
                            rec[b] = x;
                        }
                        n = TRI_COVER_MAX / 2u;
                        cut = tri_minf(cut, rec[n - 1u].t);
                    }
                    if (tri_cover_segment(&cr, radius, spread, rmax, rc.tmin, cut, q0, q1,
                                          first, last, &rec[n]))
                        rec[n++].prim = prim;
                }
            }
        }
        if (n >= check && opaque > 0.0f) {
            const uint32_t m = tri_cover_layers(rec, n, layer);
            /* Segments found so far stay, so the last layer keeps its cover. */
            cut = tri_minf(cut, tri_cover_cut(layer, m, through, cut));
            check = n + n / 2u + 8u;
        }
    }
    uint32_t m = tri_cover_layers(rec, n, layer);
    float left = 1.0f;
    size_t cnt = 0;
    for (uint32_t i = 0; i < m && cnt < max_out; i++) {
        out[cnt] = layer[i];
        if (s->line_pts) out[cnt].prim_id = tri_shared_prim(s, layer[i].prim_id);
        cnt++;
        left *= 1.0f - layer[i].coverage;
        if (opaque > 0.0f && left <= through) break;
    }
    return cnt;
}

size_t lrt_tri_intersect_n(const lrt_tri_scene *s, const lrt_ray *ray,
                           lrt_hit *out, size_t max_hits) {
    return tri_intersect_n_impl(s, ray, out, max_hits, 0, 0.0f, 0.0f);
}

size_t lrt_tri_intersect_n_window(const lrt_tri_scene *s, const lrt_ray *ray,
                                  lrt_hit *out, size_t max_hits,
                                  float rel_window, float min_window) {
    size_t n = tri_intersect_n_impl(s, ray, out, max_hits, 1, rel_window, min_window);
    if (n > 0) {
        const float w0 = fabsf(out[0].t) * rel_window;
        const float limit = out[0].t + (w0 < min_window ? min_window : w0);
        while (n > 1 && out[n - 1].t > limit) n--;
    }
    return n;
}

/* --------------------------------------------------------------------------
 * Curve (hair) scenes: capsules subdivided into short sub-segments so their
 * AABBs are tight, then run through the regular binary SAH build + BVH4
 * collapse with capsule leaf blocks.
 * ------------------------------------------------------------------------ */
#define TRI_CURVE_MAX_SUBDIV 32u

lrt_tri_scene *lrt_curve_scene_build(const float *segments, const float *radii,
                                     float constant_radius, size_t nsegs,
                                     const lrt_tri_build_options *opts,
                                     lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!segments || nsegs == 0 || nsegs > 0x07FFFFFFu ||
        (!radii && !(constant_radius > 0.0f))) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }

    lrt_tri_build_options o;
    if (opts) {
        o = *opts;
    } else {
        memset(&o, 0, sizeof(o));
    }
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    /* Pass 1: subdivision counts. Sub-segment length targets ~16 radii so
     * boxes hug the hair; capped to bound memory. */
    size_t nsub = 0;
    int bad_input = 0;
    for (size_t i = 0; i < nsegs; i++) {
        const float *p = &segments[i * 6];
        float r = radii ? radii[i] : constant_radius;
        for (int k = 0; k < 6; k++) {
            if (!isfinite(p[k])) bad_input = 1;
        }
        if (!isfinite(r) || r <= 0.0f) bad_input = 1;
        if (bad_input) break;
        float dx = p[3] - p[0], dy = p[4] - p[1], dz = p[5] - p[2];
        float len = sqrtf(dx * dx + dy * dy + dz * dz);
        uint32_t k = (uint32_t)(len / (16.0f * r));
        if (k < 1u) k = 1u;
        if (k > TRI_CURVE_MAX_SUBDIV) k = TRI_CURVE_MAX_SUBDIV;
        nsub += k;
    }
    if (bad_input) {
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    if (nsub > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    /* Pass 2: fill sub-segments + their bounds. */
    tri_subseg *subs = (tri_subseg *)malloc(nsub * sizeof(tri_subseg));
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.subsegs = subs;
    bc.ntris = nsub;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u; /* capsule blocks are 4-wide */
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.plo = (float *)malloc(nsub * 3 * sizeof(float));
    bc.phi = (float *)malloc(nsub * 3 * sizeof(float));
    bc.cen = (float *)malloc(nsub * 3 * sizeof(float));
    bc.indices = (uint32_t *)malloc(nsub * sizeof(uint32_t));
    uint32_t bnode_cap = (uint32_t)(2 * nsub) + 512u;
    bc.node_next = 0;
    bc.node_end = bnode_cap;
    bc.bnodes = (tri_bnode *)malloc((size_t)bnode_cap * sizeof(tri_bnode));
    if (!subs || !bc.plo || !bc.phi || !bc.cen || !bc.indices || !bc.bnodes) {
        free(subs);
        free(bc.plo);
        free(bc.phi);
        free(bc.cen);
        free(bc.indices);
        free(bc.bnodes);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    size_t w = 0;
    for (size_t i = 0; i < nsegs; i++) {
        const float *p = &segments[i * 6];
        float r = radii ? radii[i] : constant_radius;
        float dx = p[3] - p[0], dy = p[4] - p[1], dz = p[5] - p[2];
        float len = sqrtf(dx * dx + dy * dy + dz * dz);
        uint32_t k = (uint32_t)(len / (16.0f * r));
        if (k < 1u) k = 1u;
        if (k > TRI_CURVE_MAX_SUBDIV) k = TRI_CURVE_MAX_SUBDIV;
        for (uint32_t j = 0; j < k; j++, w++) {
            tri_subseg *ss = &subs[w];
            float f0 = (float)j / (float)k;
            float f1 = (float)(j + 1) / (float)k;
            for (int a = 0; a < 3; a++) {
                ss->p0[a] = p[a] + (p[3 + a] - p[a]) * f0;
                ss->p1[a] = p[a] + (p[3 + a] - p[a]) * f1;
            }
            ss->r = r;
            ss->u0 = f0;
            ss->u1 = f1;
            ss->prim = (uint32_t)i;
            for (int a = 0; a < 3; a++) {
                float lo = tri_box_sub(tri_minf(ss->p0[a], ss->p1[a]), r);
                float hi = tri_box_add(tri_maxf(ss->p0[a], ss->p1[a]), r);
                bc.plo[w * 3 + a] = lo;
                bc.phi[w * 3 + a] = hi;
                bc.cen[w * 3 + a] = 0.5f * (lo + hi);
            }
            bc.indices[w] = (uint32_t)w;
        }
    }

#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && nsub >= 4096) {
        bc.par_threads = num_threads;
        bc.par_scratch = (uint32_t *)malloc(nsub * sizeof(uint32_t));
        if (!bc.par_scratch) bc.par_threads = 0;
    }
#endif

    uint32_t b_root = tri_build_binary(&bc, num_threads);

    lrt_tri_scene *s = NULL;
    if (!bc.failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc.failed = 1;
    }
    if (!bc.failed) {
        s->layout = 4;
        s->curve = 1;
        s->prim_kind = TRI_PRIM_CURVE;
        s->block_stride = (uint32_t)sizeof(lrt_crv4);
        uint32_t node_cap, block_cap;
        tri_collapse_caps(&bc, 4, b_root, &node_cap, &block_cap);
        s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
            64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        s->blocks = tri_aligned_alloc(64, (size_t)block_cap * sizeof(lrt_crv4));
        if (!s->nodes4 || !s->blocks) {
            bc.failed = 1;
        } else {
            tri_collapse_ctx cc;
            memset(&cc, 0, sizeof(cc));
            cc.bc = &bc;
            cc.s = s;
            cc.node_cap = node_cap;
            cc.block_cap = block_cap;
            cc.width = 4;
            const tri_bnode *rootn = &bc.bnodes[b_root];
            cc.root_area = tri_surface_area(rootn->lo, rootn->hi);
            if (cc.root_area <= 0.0f) cc.root_area = 1.0f;
            for (int a = 0; a < 3; a++) {
                s->root_lo[a] = rootn->lo[a];
                s->root_hi[a] = rootn->hi[a];
            }
            if (rootn->count > 0) {
                s->root = tri_emit_leaf(&cc, rootn);
            } else {
                s->root = tri_collapse(&cc, b_root, 0);
            }
            if (cc.failed) {
                bc.failed = 1;
            } else {
                s->stats.node_count = s->node_count;
                s->stats.leaf_count = cc.leaf_count;
                s->stats.max_depth = cc.max_depth;
                s->stats.memory_bytes =
                    (size_t)s->node_count * sizeof(lrt_bvh4_node) +
                    (size_t)s->block_count * sizeof(lrt_crv4);
                s->stats.sah_cost = (float)(TRI_TRAV_COST * cc.sah_inner +
                                            TRI_ISECT_COST * cc.sah_leaf);
            }
        }
    }

    free(subs);
    free(bc.plo);
    free(bc.phi);
    free(bc.cen);
    free(bc.indices);
    free(bc.bnodes);
    free(bc.par_scratch);

    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

#if LRT_TRI_HAS_SSE4
    s->kernel_name = "curve-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = "curve-bvh4/scalar";
#endif
    return s;
}

/* Round-linear (Embree-style) hair scene: one tapered-cone segment per pair of
 * consecutive strand points, capped by end spheres, with CSG joint clipping
 * against the strand neighbors. No sub-segment subdivision (segments are short);
 * each leaf primitive is a full segment and reports its global index. */
static lrt_tri_scene *tri_roundcurve_build(const lrt_hair_strands *strands,
                                           const lrt_tri_build_options *opts,
                                           lrt_result *err, int shared) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!strands || !strands->points || !strands->strand_first ||
        !strands->strand_count || strands->nstrands == 0 ||
        strands->npoints == 0 ||
        (!strands->radius && !(strands->constant_radius > 0.0f))) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }

    const float *P = strands->points;
    const float *R = strands->radius;
    const float CR = strands->constant_radius;
    const uint32_t *sf = strands->strand_first;
    const uint32_t *scnt = strands->strand_count;
    const size_t npts = strands->npoints;

    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    /* Pass 1: count segments + range-check the strand offsets. */
    size_t nseg = 0, nshared = 0; /* nshared: points of the strands used */
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        if ((size_t)first + (size_t)cnt > npts) {
            tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
            return NULL;
        }
        nseg += (size_t)(cnt - 1u);
        nshared += cnt;
    }
    if (nseg == 0) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    if (nseg > 0x07FFFFFFu || (shared && nshared > 0x7FFFFFFFu)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    tri_rlcseg *segs = (tri_rlcseg *)malloc(nseg * sizeof(tri_rlcseg));
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.rlcsegs = segs;
    bc.ntris = nseg;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u; /* round-linear blocks are 4-wide */
    /* Honor the caller's quality. FAST routes through the parallel Morton LBVH
     * below (same path the mesh FAST build uses) instead of the recursive,
     * serial-top-level binned SAH -- the SAH build dominated curve-heavy scenes
     * (Island isIronwoodA1: 3M hair segments, ~2s, barely scaling past ~2 cores)
     * and its 2*nseg bnode arena drove peak RSS. LBVH is fully parallel and uses
     * a much smaller frontier. Same closest hits, so renders are byte-identical. */
    bc.quality = (o.quality == LRT_TRI_BUILD_FAST) ? LRT_TRI_BUILD_FAST
                                                   : LRT_TRI_BUILD_DEFAULT;
    bc.emit_kind = shared ? TRI_PRIM_RLSHARED : TRI_PRIM_RLCURVE;
    bc.plo = (float *)malloc(nseg * 3 * sizeof(float));
    bc.phi = (float *)malloc(nseg * 3 * sizeof(float));
    bc.cen = (float *)malloc(nseg * 3 * sizeof(float));
    bc.indices = (uint32_t *)malloc(nseg * sizeof(uint32_t));
    uint32_t bnode_cap = (uint32_t)(2 * nseg) + 512u;
    bc.node_next = 0;
    bc.node_end = bnode_cap;
    bc.bnodes = (tri_bnode *)malloc((size_t)bnode_cap * sizeof(tri_bnode));
    float *line_pts = NULL;
    uint32_t *line_start = NULL, *line_rank = NULL;
    if (shared) {
        line_pts = (float *)malloc(nshared * 4u * sizeof(float));
        line_start = (uint32_t *)calloc(tri_shared_words((uint32_t)nshared), sizeof(uint32_t));
        line_rank = (uint32_t *)malloc(tri_shared_blocks((uint32_t)nshared) * sizeof(uint32_t));
    }
    const int shared_oom = shared && (!line_pts || !line_start || !line_rank);
    if (shared_oom || !segs || !bc.plo || !bc.phi || !bc.cen || !bc.indices || !bc.bnodes) {
        free(line_pts);
        free(line_start);
        free(line_rank);
        free(segs);
        free(bc.plo);
        free(bc.phi);
        free(bc.cen);
        free(bc.indices);
        free(bc.bnodes);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    /* Pass 2: build segments + per-segment cone AABBs (box around end spheres).
     * Neighbor px == +INF marks a strand endpoint (no joint to clip against). */
    const float INF = TRI_INF_F;
    int bad_input = 0;
    size_t w = 0, q = 0; /* q: first shared point of the strand */
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        if (shared) {
            line_start[q >> 5] |= 1u << (q & 31u);
            for (uint32_t j = 0; j < cnt; j++) {
                memcpy(&line_pts[(q + j) * 4u], &P[((size_t)first + j) * 3u], 3u * sizeof(float));
                line_pts[(q + j) * 4u + 3u] = R ? R[first + j] : CR;
            }
        }
        for (uint32_t j = 0; j + 1u < cnt; j++, w++) {
            tri_rlcseg *rs = &segs[w];
            uint32_t i0 = first + j, i1 = first + j + 1u;
            float r0 = R ? R[i0] : CR;
            float r1 = R ? R[i1] : CR;
            for (int a = 0; a < 3; a++) {
                rs->p0[a] = P[(size_t)i0 * 3 + a];
                rs->p1[a] = P[(size_t)i1 * 3 + a];
            }
            rs->r0 = r0;
            rs->r1 = r1;
            if (j > 0u) {
                uint32_t il = first + j - 1u;
                for (int a = 0; a < 3; a++) rs->pL[a] = P[(size_t)il * 3 + a];
                rs->rL = R ? R[il] : CR;
            } else {
                rs->pL[0] = rs->pL[1] = rs->pL[2] = INF;
                rs->rL = 0.0f;
            }
            if (j + 2u < cnt) {
                uint32_t ir = first + j + 2u;
                for (int a = 0; a < 3; a++) rs->pR[a] = P[(size_t)ir * 3 + a];
                rs->rR = R ? R[ir] : CR;
            } else {
                rs->pR[0] = rs->pR[1] = rs->pR[2] = INF;
                rs->rR = 0.0f;
            }
            rs->prim = shared ? (uint32_t)(q + j) : (uint32_t)w;

            for (int a = 0; a < 3; a++) {
                if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a])) bad_input = 1;
            }
            if (!isfinite(r0) || !isfinite(r1) || (r0 <= 0.0f && r1 <= 0.0f))
                bad_input = 1;
            float r0v = r0 > 0.0f ? r0 : 0.0f, r1v = r1 > 0.0f ? r1 : 0.0f;
            for (int a = 0; a < 3; a++) {
                float lo = tri_minf(tri_box_sub(rs->p0[a], r0v), tri_box_sub(rs->p1[a], r1v));
                float hi = tri_maxf(tri_box_add(rs->p0[a], r0v), tri_box_add(rs->p1[a], r1v));
                bc.plo[w * 3 + a] = lo;
                bc.phi[w * 3 + a] = hi;
                bc.cen[w * 3 + a] = 0.5f * (lo + hi);
            }
            bc.indices[w] = (uint32_t)w;
        }
        q += cnt;
    }
    for (uint32_t k = 0, n = 0; shared && k < (uint32_t)nshared; k += 32u) {
        if (k % 512u == 0u) line_rank[k / 512u] = n;
        n += tri_popcount32(line_start[k / 32u]);
    }
    if (bad_input) {
        free(line_pts);
        free(line_start);
        free(line_rank);
        free(segs);
        free(bc.plo);
        free(bc.phi);
        free(bc.cen);
        free(bc.indices);
        free(bc.bnodes);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && nseg >= 4096) {
        bc.par_threads = num_threads;
        bc.par_scratch = (uint32_t *)malloc(nseg * sizeof(uint32_t));
        if (!bc.par_scratch) bc.par_threads = 0;
    }
#endif

    /* LBVH preprocessing (Morton sort) for the FAST path -- mirrors
     * tri_scene_build_impl. Centroids (bc.cen) are already filled above. */
    uint64_t *lbvh_keys = NULL, *lbvh_tmp = NULL;
    if (bc.quality == LRT_TRI_BUILD_FAST) {
        lbvh_keys = (uint64_t *)malloc(nseg * sizeof(uint64_t));
        lbvh_tmp = (uint64_t *)malloc(nseg * sizeof(uint64_t));
        if (!lbvh_keys || !lbvh_tmp) {
            free(lbvh_keys);
            free(lbvh_tmp);
            free(line_pts);
            free(line_start);
            free(line_rank);
            free(segs);
            free(bc.plo);
            free(bc.phi);
            free(bc.cen);
            free(bc.indices);
            free(bc.bnodes);
            free(bc.par_scratch);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        tri_morton_encode(&bc, lbvh_keys, num_threads);
        const uint64_t *sorted = tri_radix_sort_keys(lbvh_keys, lbvh_tmp, nseg);
        for (size_t i = 0; i < nseg; i++) bc.indices[i] = (uint32_t)sorted[i];
        bc.lbvh_keys = sorted;
        uint32_t bw = 1u << bc.block_shift;
        bc.lbvh_leaf = 2u * bw;
        if (bc.lbvh_leaf > max_leaf) bc.lbvh_leaf = max_leaf;
        /* Centroids are only needed for the Morton encode (the LBVH build uses
         * plo/phi + the sorted order); free them now to offset the Morton-key
         * buffers (the SAH path keeps cen for binning, so free only here). */
        free(bc.cen);
        bc.cen = NULL;
    }

    uint32_t b_root = (bc.quality == LRT_TRI_BUILD_FAST)
                          ? tri_build_lbvh(&bc, num_threads)
                          : tri_build_binary(&bc, num_threads);
    free(lbvh_keys);
    free(lbvh_tmp);

    lrt_tri_scene *s = NULL;
    if (!bc.failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc.failed = 1;
    }
    if (!bc.failed) {
        s->layout = 4;
        s->curve = 0; /* dispatched via prim_kind, not the legacy curve flag */
        s->prim_kind = bc.emit_kind;
        s->block_stride = shared ? 4u * (uint32_t)sizeof(uint32_t) : (uint32_t)sizeof(lrt_rlc4);
        s->line_pts = line_pts; /* owned by the scene from here on */
        s->line_start = line_start;
        s->line_rank = line_rank;
        s->line_npts = (uint32_t)nshared;
        line_pts = NULL;
        line_start = line_rank = NULL;
        uint32_t node_cap, block_cap;
        tri_collapse_caps(&bc, 4, b_root, &node_cap, &block_cap);
        s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
            64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        s->blocks = tri_aligned_alloc(64, (size_t)block_cap * s->block_stride);
        if (!s->nodes4 || !s->blocks) {
            bc.failed = 1;
        } else {
            tri_collapse_ctx cc;
            memset(&cc, 0, sizeof(cc));
            cc.bc = &bc;
            cc.s = s;
            cc.node_cap = node_cap;
            cc.block_cap = block_cap;
            cc.width = 4;
            const tri_bnode *rootn = &bc.bnodes[b_root];
            cc.root_area = tri_surface_area(rootn->lo, rootn->hi);
            if (cc.root_area <= 0.0f) cc.root_area = 1.0f;
            for (int a = 0; a < 3; a++) {
                s->root_lo[a] = rootn->lo[a];
                s->root_hi[a] = rootn->hi[a];
            }
            if (rootn->count > 0) {
                s->root = tri_emit_leaf(&cc, rootn);
            } else {
                s->root = tri_collapse(&cc, b_root, 0);
            }
            if (cc.failed) {
                bc.failed = 1;
            } else {
                s->stats.node_count = s->node_count;
                s->stats.leaf_count = cc.leaf_count;
                s->stats.max_depth = cc.max_depth;
                s->stats.memory_bytes =
                    (size_t)s->node_count * sizeof(lrt_bvh4_node) +
                    (size_t)s->block_count * s->block_stride;
                s->stats.sah_cost = (float)(TRI_TRAV_COST * cc.sah_inner +
                                            TRI_ISECT_COST * cc.sah_leaf);
            }
        }
    }

    free(segs);
    free(bc.plo);
    free(bc.phi);
    free(bc.cen);
    free(bc.indices);
    free(bc.bnodes);
    free(bc.par_scratch);

    free(line_pts);
    free(line_start);
    free(line_rank);
    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    if (shared) s->shade_nprims = (uint32_t)nseg;
    else tri_build_shade_data(s); /* per-segment p0/r0/p1/r1 from the rlc leaves */

#if LRT_TRI_NEON_SHIM
    s->kernel_name = "rlcurve-bvh4/scalar"; /* NEON leaf slower here; uses scalar */
#elif LRT_TRI_HAS_SSE4
    s->kernel_name = "rlcurve-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = "rlcurve-bvh4/scalar";
#endif
    return s;
}

lrt_tri_scene *lrt_roundcurve_scene_build(const lrt_hair_strands *strands,
                                          const lrt_tri_build_options *opts,
                                          lrt_result *err) {
    return tri_roundcurve_build(strands, opts, err, 0);
}

lrt_tri_scene *lrt_roundcurve_shared_scene_build(const lrt_hair_strands *strands,
                                                 const lrt_tri_build_options *opts,
                                                 lrt_result *err) {
    return tri_roundcurve_build(strands, opts, err, 1);
}

/* aabb-scene scratch helpers (defined with the custom-geometry builders below) */
static int tri_alloc_aabb_scratch(tri_build_ctx *bc, size_t nprims);
static void tri_free_aabb_scratch(tri_build_ctx *bc);

/* Flat (ribbon) linear curve scene: one ray-facing ribbon per strand segment
 * (varying radius). Same strand input + per-segment cone AABB as the round
 * curves, but no neighbor data (ribbons do not CSG-clip joints). */
lrt_tri_scene *lrt_flatcurve_scene_build(const lrt_hair_strands *strands,
                                         const lrt_tri_build_options *opts,
                                         lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!strands || !strands->points || !strands->strand_first ||
        !strands->strand_count || strands->nstrands == 0 ||
        strands->npoints == 0 ||
        (!strands->radius && !(strands->constant_radius > 0.0f))) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    const float *P = strands->points;
    const float *R = strands->radius;
    const float CR = strands->constant_radius;
    const uint32_t *sf = strands->strand_first;
    const uint32_t *scnt = strands->strand_count;
    const size_t npts = strands->npoints;

    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    size_t nseg = 0;
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        if ((size_t)first + (size_t)cnt > npts) {
            tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
            return NULL;
        }
        nseg += (size_t)(cnt - 1u);
    }
    if (nseg == 0) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    if (nseg > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    tri_rlcseg *segs = (tri_rlcseg *)calloc(nseg, sizeof(tri_rlcseg));
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.rlcsegs = segs;
    bc.ntris = nseg;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.emit_kind = TRI_PRIM_FLATCURVE;
    if (!segs || tri_alloc_aabb_scratch(&bc, nseg)) {
        free(segs);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad_input = 0;
    size_t w = 0;
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        for (uint32_t j = 0; j + 1u < cnt; j++, w++) {
            tri_rlcseg *rs = &segs[w];
            uint32_t i0 = first + j, i1 = first + j + 1u;
            float r0 = R ? R[i0] : CR;
            float r1 = R ? R[i1] : CR;
            for (int a = 0; a < 3; a++) {
                rs->p0[a] = P[(size_t)i0 * 3 + a];
                rs->p1[a] = P[(size_t)i1 * 3 + a];
            }
            rs->r0 = r0;
            rs->r1 = r1;
            rs->prim = (uint32_t)w;
            for (int a = 0; a < 3; a++) {
                if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a])) bad_input = 1;
            }
            if (!isfinite(r0) || !isfinite(r1) || (r0 <= 0.0f && r1 <= 0.0f))
                bad_input = 1;
            float r0v = r0 > 0.0f ? r0 : 0.0f, r1v = r1 > 0.0f ? r1 : 0.0f;
            for (int a = 0; a < 3; a++) {
                float lo = tri_minf(tri_box_sub(rs->p0[a], r0v), tri_box_sub(rs->p1[a], r1v));
                float hi = tri_maxf(tri_box_add(rs->p0[a], r0v), tri_box_add(rs->p1[a], r1v));
                bc.plo[w * 3 + a] = lo;
                bc.phi[w * 3 + a] = hi;
                bc.cen[w * 3 + a] = 0.5f * (lo + hi);
            }
            bc.indices[w] = (uint32_t)w;
        }
    }
    if (bad_input) {
        tri_free_aabb_scratch(&bc);
        free(segs);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s = NULL;
    {
        /* like tri_finish_aabb_build but with the flat block stride */
#if LRT_TRI_HAS_THREADS
        if (num_threads > 1 && nseg >= 4096) {
            bc.par_threads = num_threads;
            bc.par_scratch = (uint32_t *)malloc(nseg * sizeof(uint32_t));
            if (!bc.par_scratch) bc.par_threads = 0;
        }
#endif
        uint32_t b_root = tri_build_binary(&bc, num_threads);
        if (!bc.failed) {
            s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
            if (!s) bc.failed = 1;
        }
        if (!bc.failed) {
            s->layout = 4;
            s->prim_kind = TRI_PRIM_FLATCURVE;
            s->block_stride = (uint32_t)sizeof(lrt_flat4);
            uint32_t node_cap, block_cap;
            tri_collapse_caps(&bc, 4, b_root, &node_cap, &block_cap);
            s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
                64, (size_t)node_cap * sizeof(lrt_bvh4_node));
            s->blocks =
                tri_aligned_alloc(64, (size_t)block_cap * sizeof(lrt_flat4));
            if (!s->nodes4 || !s->blocks)
                bc.failed = 1;
            else if (tri_collapse_into(s, &bc, b_root, node_cap, block_cap))
                bc.failed = 1;
        }
    }
    tri_free_aabb_scratch(&bc);
    free(segs);
    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    tri_build_shade_data(s); /* per-segment p0/r0/p1/r1 from the flat leaves */
#if LRT_TRI_HAS_SSE4
    s->kernel_name = "flatcurve-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = "flatcurve-bvh4/scalar";
#endif
    return s;
}

/* ---- Ruled ribbon scenes ------------------------------------------------- *
 * Each segment is an independent ruled ribbon S(u,v) = C(u) + v*w(u) over
 * u,v in [0,1]x[-1,1]; share endpoints for C0 continuity. The BVH is built
 * from per-segment AABBs exactly as for the other AABB-driven kinds, and the
 * leaves are the SoA ribbon blocks traced by the scalar ribbon kernels. */

/* Expand [lo,hi] by the two ribbon corners p +- w. */
static inline void tri_rib_expand(float lo[3], float hi[3], const float p[3],
                                  const float w[3]) {
    for (int a = 0; a < 3; a++) {
        float c0 = tri_box_sub(p[a], w[a]);
        float c1 = tri_box_add(p[a], w[a]);
        float l = tri_minf(c0, c1), h = tri_maxf(c0, c1);
        if (l < lo[a]) lo[a] = l;
        if (h > hi[a]) hi[a] = h;
    }
}

/* Expand [lo,hi] by the corners of ribbon lane `lane` of leaf block `blk`.
 * kind selects the corner set; shared by the builders and tri_leaf_box. */
static void tri_ribbon_prim_aabb(int kind, const void *blk, int lane,
                                 float lo[3], float hi[3]) {
    if (kind == TRI_PRIM_RIBBON) {
        const lrt_ribbon4 *b = (const lrt_ribbon4 *)blk;
        const float p0[3] = {b->p0x[lane], b->p0y[lane], b->p0z[lane]};
        const float p1[3] = {b->p1x[lane], b->p1y[lane], b->p1z[lane]};
        const float p2[3] = {b->p2x[lane], b->p2y[lane], b->p2z[lane]};
        const float w0[3] = {b->w0x[lane], b->w0y[lane], b->w0z[lane]};
        const float w1[3] = {b->w1x[lane], b->w1y[lane], b->w1z[lane]};
        tri_rib_expand(lo, hi, p0, w0);
        tri_rib_expand(lo, hi, p1, w0);
        tri_rib_expand(lo, hi, p1, w1);
        tri_rib_expand(lo, hi, p2, w1);
    } else if (kind == TRI_PRIM_RFRIBBON) {
        const lrt_rfribbon4 *b = (const lrt_rfribbon4 *)blk;
        const float p0[3] = {b->p0x[lane], b->p0y[lane], b->p0z[lane]};
        const float p1[3] = {b->p1x[lane], b->p1y[lane], b->p1z[lane]};
        const float p2[3] = {b->p2x[lane], b->p2y[lane], b->p2z[lane]};
        const float rm = 0.5f * (b->r0[lane] + b->r1[lane]);
        const float r0[3] = {b->r0[lane], b->r0[lane], b->r0[lane]};
        const float rmv[3] = {rm, rm, rm};
        const float r1[3] = {b->r1[lane], b->r1[lane], b->r1[lane]};
        tri_rib_expand(lo, hi, p0, r0);
        tri_rib_expand(lo, hi, p1, rmv);
        tri_rib_expand(lo, hi, p2, r1);
    } else { /* TRI_PRIM_RIBBON3 */
        const lrt_ribbon3_4 *b = (const lrt_ribbon3_4 *)blk;
        const float pp[4][3] = {{b->p0x[lane], b->p0y[lane], b->p0z[lane]},
                               {b->p1x[lane], b->p1y[lane], b->p1z[lane]},
                               {b->p2x[lane], b->p2y[lane], b->p2z[lane]},
                               {b->p3x[lane], b->p3y[lane], b->p3z[lane]}};
        const float w0[3] = {b->w0x[lane], b->w0y[lane], b->w0z[lane]};
        const float w1[3] = {b->w1x[lane], b->w1y[lane], b->w1z[lane]};
        for (int i = 0; i < 4; i++) {
            tri_rib_expand(lo, hi, pp[i], w0);
            tri_rib_expand(lo, hi, pp[i], w1);
        }
    }
}

/* Fill bc->plo/phi/cen/indices from the ribbon segments of bc->emit_kind. */
static void tri_ribbon_fill_aabb(tri_build_ctx *bc, int kind, size_t nseg) {
    for (size_t i = 0; i < nseg; i++) {
        float lo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
        float hi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
        if (kind == TRI_PRIM_RIBBON) {
            const tri_ribseg *rs = &bc->ribsegs[i];
            tri_rib_expand(lo, hi, rs->p0, rs->w0);
            tri_rib_expand(lo, hi, rs->p1, rs->w0);
            tri_rib_expand(lo, hi, rs->p1, rs->w1);
            tri_rib_expand(lo, hi, rs->p2, rs->w1);
        } else if (kind == TRI_PRIM_RFRIBBON) {
            const tri_rfribseg *rs = &bc->rfribsegs[i];
            const float rm = 0.5f * (rs->r0 + rs->r1);
            const float r0[3] = {rs->r0, rs->r0, rs->r0};
            const float rmv[3] = {rm, rm, rm};
            const float r1[3] = {rs->r1, rs->r1, rs->r1};
            tri_rib_expand(lo, hi, rs->p0, r0);
            tri_rib_expand(lo, hi, rs->p1, rmv);
            tri_rib_expand(lo, hi, rs->p2, r1);
        } else {
            const tri_rib3seg *rs = &bc->rib3segs[i];
            const float *pp[4] = {rs->p0, rs->p1, rs->p2, rs->p3};
            for (int j = 0; j < 4; j++) {
                tri_rib_expand(lo, hi, pp[j], rs->w0);
                tri_rib_expand(lo, hi, pp[j], rs->w1);
            }
        }
        for (int a = 0; a < 3; a++) {
            bc->plo[i * 3 + a] = lo[a];
            bc->phi[i * 3 + a] = hi[a];
            bc->cen[i * 3 + a] = 0.5f * (lo[a] + hi[a]);
        }
        bc->indices[i] = (uint32_t)i;
    }
}

static lrt_tri_scene *tri_finish_aabb_build(tri_build_ctx *bc, size_t nprims,
                                            int prim_kind, unsigned num_threads,
                                            lrt_result *err);

/* Shared tail of the three ribbon builders: scratch, AABBs, BVH, blocks,
 * shade data. bc->ribsegs/rfribsegs/rib3segs and block_stride are pre-set. */
static lrt_tri_scene *tri_ribbon_finish(tri_build_ctx *bc, size_t nseg,
                                        int prim_kind,
                                        const lrt_tri_build_options *opts,
                                        lrt_result *err) {
    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;
    bc->ntris = nseg;
    bc->max_leaf = max_leaf;
    bc->block_shift = 2u;
    bc->quality = LRT_TRI_BUILD_DEFAULT;
    bc->emit_kind = prim_kind;
    if (tri_alloc_aabb_scratch(bc, nseg)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    tri_ribbon_fill_aabb(bc, prim_kind, nseg);
    lrt_tri_scene *s = tri_finish_aabb_build(bc, nseg, prim_kind, num_threads,
                                            err);
    tri_free_aabb_scratch(bc);
    if (!s) return NULL;
    s->original_ntris = (uint32_t)nseg;
    tri_build_shade_data(s);
    s->kernel_name = "ribbon-bvh4/scalar";
    return s;
}

lrt_tri_scene *lrt_ribbon_scene_build(const lrt_ribbon_segments *segs,
                                      const lrt_tri_build_options *opts,
                                      lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->w0 || !segs->w1 ||
        segs->nseg == 0 || segs->nseg > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    size_t nseg = segs->nseg;
    tri_ribseg *src = (tri_ribseg *)malloc(nseg * sizeof(tri_ribseg));
    if (!src) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0;
    for (size_t i = 0; i < nseg; i++) {
        tri_ribseg *rs = &src[i];
        for (int a = 0; a < 3; a++) {
            rs->p0[a] = segs->p0[i * 3 + a];
            rs->p1[a] = segs->p1[i * 3 + a];
            rs->p2[a] = segs->p2[i * 3 + a];
            rs->w0[a] = segs->w0[i * 3 + a];
            rs->w1[a] = segs->w1[i * 3 + a];
            if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a]) ||
                !isfinite(rs->p2[a]) || !isfinite(rs->w0[a]) ||
                !isfinite(rs->w1[a]))
                bad = 1;
        }
        rs->prim = (uint32_t)i;
    }
    lrt_tri_scene *s = NULL;
    if (bad) {
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
    } else {
        tri_build_ctx bc;
        memset(&bc, 0, sizeof(bc));
        bc.ribsegs = src;
        bc.block_stride = (uint32_t)sizeof(lrt_ribbon4);
        s = tri_ribbon_finish(&bc, nseg, TRI_PRIM_RIBBON, opts, err);
    }
    free(src);
    return s;
}

lrt_tri_scene *lrt_rfribbon_scene_build(const lrt_rfribbon_segments *segs,
                                        const lrt_tri_build_options *opts,
                                        lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->r0 ||
        !segs->r1 || segs->nseg == 0 || segs->nseg > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    size_t nseg = segs->nseg;
    tri_rfribseg *src = (tri_rfribseg *)malloc(nseg * sizeof(tri_rfribseg));
    if (!src) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0, any_r = 0;
    for (size_t i = 0; i < nseg; i++) {
        tri_rfribseg *rs = &src[i];
        for (int a = 0; a < 3; a++) {
            rs->p0[a] = segs->p0[i * 3 + a];
            rs->p1[a] = segs->p1[i * 3 + a];
            rs->p2[a] = segs->p2[i * 3 + a];
            if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a]) ||
                !isfinite(rs->p2[a]))
                bad = 1;
        }
        float r0 = segs->r0[i], r1 = segs->r1[i];
        if (!isfinite(r0) || !isfinite(r1)) bad = 1;
        rs->r0 = r0 > 0.0f ? r0 : 0.0f;
        rs->r1 = r1 > 0.0f ? r1 : 0.0f;
        if (rs->r0 > 0.0f || rs->r1 > 0.0f) any_r = 1;
        rs->prim = (uint32_t)i;
    }
    if (!bad && !any_r) bad = 1;
    lrt_tri_scene *s = NULL;
    if (bad) {
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
    } else {
        tri_build_ctx bc;
        memset(&bc, 0, sizeof(bc));
        bc.rfribsegs = src;
        bc.block_stride = (uint32_t)sizeof(lrt_rfribbon4);
        s = tri_ribbon_finish(&bc, nseg, TRI_PRIM_RFRIBBON, opts, err);
    }
    free(src);
    return s;
}

lrt_tri_scene *lrt_ribbon3_scene_build(const lrt_ribbon3_segments *segs,
                                       const lrt_tri_build_options *opts,
                                       lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->p3 ||
        !segs->w0 || !segs->w1 || segs->nseg == 0 ||
        segs->nseg > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    size_t nseg = segs->nseg;
    tri_rib3seg *src = (tri_rib3seg *)malloc(nseg * sizeof(tri_rib3seg));
    if (!src) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0;
    for (size_t i = 0; i < nseg; i++) {
        tri_rib3seg *rs = &src[i];
        for (int a = 0; a < 3; a++) {
            rs->p0[a] = segs->p0[i * 3 + a];
            rs->p1[a] = segs->p1[i * 3 + a];
            rs->p2[a] = segs->p2[i * 3 + a];
            rs->p3[a] = segs->p3[i * 3 + a];
            rs->w0[a] = segs->w0[i * 3 + a];
            rs->w1[a] = segs->w1[i * 3 + a];
            if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a]) ||
                !isfinite(rs->p2[a]) || !isfinite(rs->p3[a]) ||
                !isfinite(rs->w0[a]) || !isfinite(rs->w1[a]))
                bad = 1;
        }
        rs->prim = (uint32_t)i;
    }
    lrt_tri_scene *s = NULL;
    if (bad) {
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
    } else {
        tri_build_ctx bc;
        memset(&bc, 0, sizeof(bc));
        bc.rib3segs = src;
        bc.block_stride = (uint32_t)sizeof(lrt_ribbon3_4);
        s = tri_ribbon_finish(&bc, nseg, TRI_PRIM_RIBBON3, opts, err);
    }
    free(src);
    return s;
}
/* Round cubic-Bezier curve scene. cps = 16*nseg floats (per segment: 4 control
 * points, each xyz + radius). Each segment is an independent cubic tube; share
 * endpoints across segments for C0 continuity. */
lrt_tri_scene *lrt_bezcurve_scene_build(const float *cps, size_t nseg,
                                        const lrt_tri_build_options *opts,
                                        lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!cps || nseg == 0 || nseg > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    /* Pre-subdivide each cubic into TRI_BEZ_BUILD_SPLIT tight sub-arcs (de
     * Casteljau) so the BVH culls well. The sub-cubics are computed on the fly
     * (here for AABBs, again in tri_emit_leaf) rather than materialized into a
     * temporary array - the original cubics are the only geometry input. The hit
     * keeps the ORIGINAL segment id (seg = sub / K). */
    const uint32_t K = TRI_BEZ_BUILD_SPLIT;
    if (nseg > 0x07FFFFFFu / K) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    size_t nsub = nseg * (size_t)K;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nsub;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.bez_cps = cps;
    bc.bez_split = K;
    bc.emit_kind = TRI_PRIM_BEZCURVE;
    if (tri_alloc_aabb_scratch(&bc, nsub)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    /* AABB = box around the sub-cubic's 4 control points dilated by their radii
     * (the convex hull of the control polygon contains the curve). */
    int bad = 0;
    for (size_t i = 0; i < nsub; i++) {
        float cp[16];
        uint32_t seg = (uint32_t)(i / K), kk = (uint32_t)(i % K);
        tri_bez_subcurve(&cps[(size_t)seg * 16], (float)kk / (float)K,
                         (float)(kk + 1) / (float)K, cp);
        float lo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
        float hi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
        for (int k = 0; k < 4; k++) {
            float rr = cp[k * 4 + 3] > 0.0f ? cp[k * 4 + 3] : 0.0f;
            for (int a = 0; a < 3; a++) {
                float c = cp[k * 4 + a];
                if (!isfinite(c)) bad = 1;
                float cl = tri_box_sub(c, rr), ch = tri_box_add(c, rr);
                if (cl < lo[a]) lo[a] = cl;
                if (ch > hi[a]) hi[a] = ch;
            }
            if (!isfinite(cp[k * 4 + 3])) bad = 1;
        }
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = lo[a];
            bc.phi[i * 3 + a] = hi[a];
            bc.cen[i * 3 + a] = 0.5f * (lo[a] + hi[a]);
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s = NULL;
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && nsub >= 4096) {
        bc.par_threads = num_threads;
        bc.par_scratch = (uint32_t *)malloc(nsub * sizeof(uint32_t));
        if (!bc.par_scratch) bc.par_threads = 0;
    }
#endif
    uint32_t b_root = tri_build_binary(&bc, num_threads);
    if (!bc.failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc.failed = 1;
    }
    if (!bc.failed) {
        s->layout = 4;
        s->prim_kind = TRI_PRIM_BEZCURVE;
        s->block_stride = (uint32_t)sizeof(lrt_bez4);
        uint32_t node_cap, block_cap;
        tri_collapse_caps(&bc, 4, b_root, &node_cap, &block_cap);
        s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
            64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        s->blocks = tri_aligned_alloc(64, (size_t)block_cap * sizeof(lrt_bez4));
        if (!s->nodes4 || !s->blocks)
            bc.failed = 1;
        else if (tri_collapse_into(s, &bc, b_root, node_cap, block_cap))
            bc.failed = 1;
    }
    tri_free_aabb_scratch(&bc);
    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    /* No curve-frame data: the build pre-subdivides each cubic into sub-arcs and
     * the reported hit u is local to the (unrecorded) sub-arc, so a global
     * segment parameter cannot be reconstructed -> lrt_tri_curve_frame rejects
     * BEZCURVE scenes. */
#if LRT_TRI_HAS_SSE4
    s->kernel_name = "bezcurve-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = "bezcurve-bvh4/scalar";
#endif
    return s;
}

/* --------------------------------------------------------------------------
 * Custom geometry + analytic sphere scenes. Both feed already-computed AABBs
 * through the same binary SAH build + BVH4 collapse as triangles/curves, with
 * a dedicated leaf-block type and leaf kernel. Layout is forced to BVH4 and
 * quality to the binary SAH (spatial splits / LBVH are triangle-specific).
 * ------------------------------------------------------------------------ */

/* Shared tail for the AABB-driven builders: run the binary build, allocate the
 * BVH4 nodes/blocks, collapse, finalize. bc.plo/phi/cen/indices/bnodes are
 * filled and owned by the caller (freed by it afterward). prim_kind selects the
 * leaf kernel; kernel_name is set accordingly. */
static lrt_tri_scene *tri_finish_aabb_build(tri_build_ctx *bc, size_t nprims,
                                            int prim_kind, unsigned num_threads,
                                            lrt_result *err) {
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && nprims >= 4096) {
        bc->par_threads = num_threads;
        bc->par_scratch = (uint32_t *)malloc(nprims * sizeof(uint32_t));
        if (!bc->par_scratch) bc->par_threads = 0;
    }
#endif
    uint32_t b_root = tri_build_binary(bc, num_threads);

    lrt_tri_scene *s = NULL;
    if (!bc->failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc->failed = 1;
    }
    if (!bc->failed) {
        s->layout = 4;
        s->prim_kind = prim_kind;
        if (!s->block_stride)
            s->block_stride = bc->block_stride ? bc->block_stride
                                               : (uint32_t)tri_block_size(4);
        uint32_t node_cap, block_cap;
        tri_collapse_caps(bc, 4, b_root, &node_cap, &block_cap);
        (void)nprims;
        s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
            64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        s->blocks = tri_aligned_alloc(64, (size_t)block_cap * s->block_stride);
        if (!s->nodes4 || !s->blocks) {
            bc->failed = 1;
        } else if (tri_collapse_into(s, bc, b_root, node_cap, block_cap)) {
            bc->failed = 1;
        }
    }
    if (bc->failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
#if LRT_TRI_HAS_SSE4
    s->kernel_name =
        prim_kind == TRI_PRIM_SPHERE ? "sphere-bvh4/" LRT_SIMD4_SUFFIX : "user-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = prim_kind == TRI_PRIM_SPHERE ? "sphere-bvh4/scalar"
                                                  : "user-bvh4/scalar";
#endif
    return s;
}

/* Allocate the build scratch (plo/phi/cen/indices/bnodes) for an nprims AABB
 * scene. Returns 0 on success (fields set in *bc), 1 on OOM (nothing leaked). */
static int tri_alloc_boxes_scratch(tri_build_ctx *bc, size_t nprims, int centroids) {
    bc->plo = (float *)malloc(nprims * 3 * sizeof(float));
    bc->phi = (float *)malloc(nprims * 3 * sizeof(float));
    bc->cen = centroids ? (float *)malloc(nprims * 3 * sizeof(float)) : NULL;
    bc->indices = (uint32_t *)malloc(nprims * sizeof(uint32_t));
    uint32_t bnode_cap = (uint32_t)(2 * nprims) + 512u;
    bc->node_next = 0;
    bc->node_end = bnode_cap;
    bc->bnodes = (tri_bnode *)malloc((size_t)bnode_cap * sizeof(tri_bnode));
    if (!bc->plo || !bc->phi || (centroids && !bc->cen) || !bc->indices || !bc->bnodes) {
        free(bc->plo);
        free(bc->phi);
        free(bc->cen);
        free(bc->indices);
        free(bc->bnodes);
        return 1;
    }
    return 0;
}

static int tri_alloc_aabb_scratch(tri_build_ctx *bc, size_t nprims) {
    return tri_alloc_boxes_scratch(bc, nprims, 1);
}

static void tri_free_aabb_scratch(tri_build_ctx *bc) {
    free(bc->plo);
    free(bc->phi);
    free(bc->cen);
    free(bc->indices);
    free(bc->bnodes);
    free(bc->par_scratch);
}

lrt_tri_scene *lrt_user_scene_build(const float *aabbs, size_t nprims,
                                    lrt_user_intersect_cb isect,
                                    lrt_user_occluded_cb occ, void *user,
                                    const lrt_tri_build_options *opts,
                                    lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!aabbs || !isect || nprims == 0 || nprims > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) {
        o = *opts;
    } else {
        memset(&o, 0, sizeof(o));
    }
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.user_aabbs = aabbs;
    bc.emit_kind = TRI_PRIM_USER;
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *b = &aabbs[i * 6];
        for (int k = 0; k < 6; k++)
            if (!isfinite(b[k])) bad = 1;
        for (int a = 0; a < 3; a++) {
            float lo = b[a], hi = b[3 + a];
            if (lo > hi) {
                float t = lo;
                lo = hi;
                hi = t;
            }
            bc.plo[i * 3 + a] = lo;
            bc.phi[i * 3 + a] = hi;
            bc.cen[i * 3 + a] = 0.5f * (lo + hi);
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, TRI_PRIM_USER, num_threads, err);
    if (s) {
        s->user_isect = isect;
        s->user_occ = occ;
        s->user_ptr = user;
    }
    tri_free_aabb_scratch(&bc);
    return s;
}

lrt_tri_scene *lrt_sphere_scene_build(const float *spheres, size_t nprims,
                                      const lrt_tri_build_options *opts,
                                      lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!spheres || nprims == 0 || nprims > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) {
        o = *opts;
    } else {
        memset(&o, 0, sizeof(o));
    }
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.spheres = spheres;
    bc.emit_kind = TRI_PRIM_SPHERE;
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *sp = &spheres[i * 4];
        for (int k = 0; k < 4; k++)
            if (!isfinite(sp[k])) bad = 1;
        float rr = sp[3] > 0.0f ? sp[3] : 0.0f; /* r<=0: degenerate point box */
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = tri_box_sub(sp[a], rr);
            bc.phi[i * 3 + a] = tri_box_add(sp[a], rr);
            bc.cen[i * 3 + a] = sp[a];
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, TRI_PRIM_SPHERE, num_threads, err);
    tri_free_aabb_scratch(&bc);
    return s;
}

int lrt_cubic_weights(int basis, float t, float w[4]) {
    const float t2 = t * t, t3 = t2 * t, it = 1 - t;
    switch (basis) {
        case LRT_CUBIC_BSPLINE:
            w[0] = it * it * it / 6; w[1] = (3 * t3 - 6 * t2 + 4) / 6;
            w[2] = (-3 * t3 + 3 * t2 + 3 * t + 1) / 6; w[3] = t3 / 6;
            return 1;
        case LRT_CUBIC_CATMULL_ROM:
            w[0] = 0.5f * (-t3 + 2 * t2 - t); w[1] = 0.5f * (3 * t3 - 5 * t2 + 2);
            w[2] = 0.5f * (-3 * t3 + 4 * t2 + t); w[3] = 0.5f * (t3 - t2);
            return 1;
        case LRT_CUBIC_BEZIER:
            w[0] = it * it * it; w[1] = 3 * it * it * t; w[2] = 3 * it * t2;
            w[3] = t3;
            return 1;
        default: return 0;
    }
}

lrt_tri_scene *lrt_cubic_curve_scene_build(const lrt_cubic_curves *c,
                                           const lrt_tri_build_options *opts,
                                           lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!c || !c->points || !c->span_first || !c->span_flags ||
        c->nspans == 0 || c->segments == 0 || c->npoints < 4 ||
        c->npoints > TRI_CUBIC_CP_MASK || !lrt_cubic_weights(c->basis, 0.0f, (float[4]){0}) ||
        c->nspans > 0x07FFFFFFu / c->segments) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    const uint32_t ns = (uint32_t)c->nspans, n = c->segments;
    int bad = 0;
    for (uint32_t i = 0; i < ns; i++) {
        /* a strand starts exactly where the previous one ended */
        const int start = (c->span_flags[i] & LRT_CUBIC_START) != 0;
        const int prev_end = i == 0 || (c->span_flags[i - 1] & LRT_CUBIC_END);
        if ((size_t)c->span_first[i] + 4u > c->npoints || start != (prev_end != 0))
            bad = 1;
    }
    if (bad || !(c->span_flags[ns - 1] & LRT_CUBIC_END)) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    for (size_t i = 0; i < c->npoints * 4u; i++)
        if (!isfinite(c->points[i])) bad = 1;
    for (size_t i = 0; c->span_radii && i < (size_t)ns * 2u; i++)
        if (!isfinite(c->span_radii[i])) bad = 1;
    if (bad || !isfinite(c->min_radius) || !(c->min_radius > 0.0f)) {
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    /* Owned curve data, in a scratch scene the evaluator can read. */
    lrt_tri_scene d;
    memset(&d, 0, sizeof(d));
    d.cubic_n = n;
    d.cubic_npts = (uint32_t)c->npoints;
    d.cubic_min_r = c->min_radius;
    d.cubic_cps = (float *)malloc(c->npoints * 4u * sizeof(float));
    d.cubic_first = (uint32_t *)malloc((size_t)ns * sizeof(uint32_t));
    d.cubic_w = (float *)calloc(tri_cubic_w_floats(n), sizeof(float));
    if (c->span_radii)
        d.cubic_rad = (float *)malloc((size_t)ns * 2u * sizeof(float));
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    int failed = !d.cubic_cps || !d.cubic_first || !d.cubic_w ||
                 (c->span_radii && !d.cubic_rad);
    lrt_tri_scene *s = NULL;
    if (!failed) failed = tri_alloc_aabb_scratch(&bc, ns);
    if (!failed) {
        memcpy(d.cubic_cps, c->points, c->npoints * 4u * sizeof(float));
        if (d.cubic_rad)
            memcpy(d.cubic_rad, c->span_radii, (size_t)ns * 2u * sizeof(float));
        for (uint32_t i = 0; i < ns; i++)
            d.cubic_first[i] =
                c->span_first[i] | (uint32_t)c->basis << TRI_CUBIC_BASIS_SHIFT |
                (c->span_flags[i] & LRT_CUBIC_START ? TRI_CUBIC_START : 0u) |
                (c->span_flags[i] & LRT_CUBIC_END ? TRI_CUBIC_END : 0u);
        for (int b = 0; b < 3; b++)
            for (uint32_t k = 0; k <= n; k++)
                lrt_cubic_weights(b, (float)k / (float)n,
                                  &d.cubic_w[((size_t)b * (n + 1u) + k) * 4u]);
        for (size_t b = 0; b < 3u; b++)
            for (size_t k = 0; k <= n; k++)
                for (size_t a = 0; a < 4u; a++)
                    d.cubic_w[((size_t)n + 1u) * 12u + (b * 4u + a) * tri_cubic_row(n) + k] =
                        d.cubic_w[(b * (n + 1u) + k) * 4u + a];
        /* Same box per segment as a stored round-linear segment's. */
        for (uint32_t i = 0; i < ns; i++) {
            float lo[3], hi[3];
            for (uint32_t k = 0; k <= n; k++) {
                float q[4];
                tri_cubic_point(&d, i, k, q);
                for (int a = 0; a < 3; a++) {
                    const float l = tri_box_sub(q[a], q[3]), h = tri_box_add(q[a], q[3]);
                    lo[a] = k ? tri_minf(lo[a], l) : l;
                    hi[a] = k ? tri_maxf(hi[a], h) : h;
                }
            }
            for (int a = 0; a < 3; a++) {
                if (!isfinite(lo[a]) || !isfinite(hi[a])) bad = 1;
                bc.plo[(size_t)i * 3u + a] = lo[a];
                bc.phi[(size_t)i * 3u + a] = hi[a];
                bc.cen[(size_t)i * 3u + a] = 0.5f * (lo[a] + hi[a]);
            }
            bc.indices[i] = i;
        }
        bc.ntris = ns;
        bc.block_shift = 2u;
        bc.quality = LRT_TRI_BUILD_DEFAULT;
        bc.emit_kind = TRI_PRIM_CUBICSPAN;
        bc.block_stride = 4u * (uint32_t)sizeof(uint32_t);
        /* A span costs about cubic_n segment tests, so keep leaves small. */
        bc.max_leaf = opts && opts->max_leaf_size ? opts->max_leaf_size : 4u;
        if (bc.max_leaf > TRI_MAX_LEAF) bc.max_leaf = TRI_MAX_LEAF;
        if (!bad)
            s = tri_finish_aabb_build(&bc, ns, TRI_PRIM_CUBICSPAN,
                                      opts && opts->num_threads ? opts->num_threads : 1u,
                                      err);
        tri_free_aabb_scratch(&bc);
    }
    if (!s) {
        free(d.cubic_cps);
        free(d.cubic_first);
        free(d.cubic_rad);
        free(d.cubic_w);
        if (failed) tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        else if (bad) tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    s->cubic_cps = d.cubic_cps;
    s->cubic_first = d.cubic_first;
    s->cubic_rad = d.cubic_rad;
    s->cubic_w = d.cubic_w;
    s->cubic_n = n;
    s->cubic_npts = d.cubic_npts;
    s->cubic_min_r = d.cubic_min_r;
    s->shade_nprims = ns * n;
#if LRT_TRI_HAS_SSE4 && !LRT_TRI_NEON_SHIM
    s->kernel_name = "cubic-span-bvh4/" LRT_SIMD4_SUFFIX;
#else
    s->kernel_name = "cubic-span-bvh4/scalar";
#endif
    return s;
}

/* Copy one leaf lane's control data into o (the shade_cps record of its kind)
 * and, for NURBS, its parameter domain into d. */
static void tri_shade_decode(int kind, const void *blk, int lane, float *o,
                             float *d) {
    switch (kind) {
        case TRI_PRIM_BILINEAR: {
            const lrt_quad4 *q = (const lrt_quad4 *)blk;
            o[0] = q->x0[lane]; o[1] = q->y0[lane]; o[2] = q->z0[lane];
            o[3] = q->x1[lane]; o[4] = q->y1[lane]; o[5] = q->z1[lane];
            o[6] = q->x2[lane]; o[7] = q->y2[lane]; o[8] = q->z2[lane];
            o[9] = q->x3[lane]; o[10] = q->y3[lane]; o[11] = q->z3[lane];
        } break;
        case TRI_PRIM_BEZPATCH: {
            const lrt_bezpatch4 *bp = (const lrt_bezpatch4 *)blk;
            for (int c = 0; c < 48; c++) o[c] = bp->cp[c][lane];
        } break;
        case TRI_PRIM_RBEZPATCH:
        case TRI_PRIM_TRIMNURBS: {
            const lrt_rbezpatch4 *rp = (const lrt_rbezpatch4 *)blk;
            for (int c = 0; c < 64; c++) o[c] = rp->cp[c][lane];
            for (int c = 0; d && c < 4; c++) d[c] = rp->dom[c][lane];
        } break;
        case TRI_PRIM_RLCURVE: {
            const lrt_rlc4 *rl = (const lrt_rlc4 *)blk;
            o[0] = rl->p0x[lane]; o[1] = rl->p0y[lane];
            o[2] = rl->p0z[lane]; o[3] = rl->r0[lane];
            o[4] = rl->p1x[lane]; o[5] = rl->p1y[lane];
            o[6] = rl->p1z[lane]; o[7] = rl->r1[lane];
        } break;
        case TRI_PRIM_FLATCURVE: {
            const lrt_flat4 *fl = (const lrt_flat4 *)blk;
            o[0] = fl->p0x[lane]; o[1] = fl->p0y[lane];
            o[2] = fl->p0z[lane]; o[3] = fl->r0[lane];
            o[4] = fl->p1x[lane]; o[5] = fl->p1y[lane];
            o[6] = fl->p1z[lane]; o[7] = fl->r1[lane];
        } break;
        case TRI_PRIM_RIBBON: {
            const lrt_ribbon4 *rb = (const lrt_ribbon4 *)blk;
            static const size_t off[5] = {
                offsetof(lrt_ribbon4, p0x), offsetof(lrt_ribbon4, p1x),
                offsetof(lrt_ribbon4, p2x), offsetof(lrt_ribbon4, w0x),
                offsetof(lrt_ribbon4, w1x)};
            for (int c = 0; c < 5; c++) {
                const float *src = (const float *)(
                    (const char *)rb + off[c]);
                for (int a = 0; a < 3; a++)
                    o[c * 3 + a] = src[a * 4 + lane];
            }
        } break;
        case TRI_PRIM_RFRIBBON: {
            const lrt_rfribbon4 *rf = (const lrt_rfribbon4 *)blk;
            static const size_t off[3] = {
                offsetof(lrt_rfribbon4, p0x),
                offsetof(lrt_rfribbon4, p1x),
                offsetof(lrt_rfribbon4, p2x)};
            for (int c = 0; c < 3; c++) {
                const float *src = (const float *)(
                    (const char *)rf + off[c]);
                for (int a = 0; a < 3; a++)
                    o[c * 3 + a] = src[a * 4 + lane];
            }
            o[9] = rf->r0[lane];
            o[10] = rf->r1[lane];
        } break;
        case TRI_PRIM_RIBBON3: {
            const lrt_ribbon3_4 *rb = (const lrt_ribbon3_4 *)blk;
            static const size_t off[6] = {
                offsetof(lrt_ribbon3_4, p0x),
                offsetof(lrt_ribbon3_4, p1x),
                offsetof(lrt_ribbon3_4, p2x),
                offsetof(lrt_ribbon3_4, p3x),
                offsetof(lrt_ribbon3_4, w0x),
                offsetof(lrt_ribbon3_4, w1x)};
            for (int c = 0; c < 6; c++) {
                const float *src = (const float *)(
                    (const char *)rb + off[c]);
                for (int a = 0; a < 3; a++)
                    o[c * 3 + a] = src[a * 4 + lane];
            }
        } break;
        default: break;
    }
}

/* Rebuild the post-hit shade arrays (per-prim_id control points + NURBS domain)
 * by scattering each leaf block's stored control points into prim_id order. The
 * leaf blocks are the intersector's own source of truth, so the result is
 * identical whether the scene was just built or loaded/mmapped from an LRTS blob
 * — which is how lrt_tri_surface_normal / lrt_tri_curve_frame work after
 * deserialization with no extra on-disk data. These kinds are BVH4-only and
 * never split a prim across leaves, so each prim_id occupies exactly one lane.
 * prim[4] is the final 16 bytes of every such leaf (pinned by _Static_asserts).
 * Idempotent; a no-op for other kinds or when shade data already exists. */
static void tri_build_shade_data(lrt_tri_scene *s) {
    if (!s || s->shade_cps || s->shade_slot || !s->blocks ||
        s->block_count == 0)
        return;
    uint8_t stride;
    int has_dom = 0;
    switch (s->prim_kind) {
        case TRI_PRIM_BILINEAR: stride = 12; break;
        case TRI_PRIM_BEZPATCH: stride = 48; break;
        case TRI_PRIM_RBEZPATCH:
        case TRI_PRIM_TRIMNURBS: stride = 64; has_dom = 1; break;
        case TRI_PRIM_RLCURVE:
        case TRI_PRIM_FLATCURVE: stride = 8; break;
        case TRI_PRIM_RIBBON: stride = 15; break;
        case TRI_PRIM_RFRIBBON: stride = 11; break;
        case TRI_PRIM_RIBBON3: stride = 18; break;
        default: return;
    }
    if (s->layout != 4 || s->block_stride < 4u * sizeof(uint32_t)) return;
    size_t prim_off = (size_t)s->block_stride - 4u * sizeof(uint32_t);

    uint32_t nprims = 0;
    int any = 0;
    for (uint32_t b = 0; b < s->block_count; b++) {
        const uint32_t *prim = (const uint32_t *)((const char *)s->blocks +
                                                  (size_t)b * s->block_stride +
                                                  prim_off);
        for (int lane = 0; lane < 4; lane++) {
            uint32_t p = prim[lane];
            if (p == LRT_TRI_NO_HIT) continue;
            if (!any || p >= nprims) nprims = p + 1u;
            any = 1;
        }
    }
    if (!any) return;
    float *cps = (float *)calloc((size_t)nprims * stride, sizeof(float));
    float *dom = has_dom ? (float *)calloc((size_t)nprims * 4, sizeof(float))
                         : NULL;
    if (!cps || (has_dom && !dom)) {
        free(cps);
        free(dom);
        return;
    }
    for (uint32_t b = 0; b < s->block_count; b++) {
        const void *blk =
            (const char *)s->blocks + (size_t)b * s->block_stride;
        const uint32_t *prim = (const uint32_t *)((const char *)blk + prim_off);
        for (int lane = 0; lane < 4; lane++) {
            uint32_t p = prim[lane];
            if (p == LRT_TRI_NO_HIT) continue;
            float *o = &cps[(size_t)p * stride];
            tri_shade_decode(s->prim_kind, blk, lane, o,
                             dom ? &dom[(size_t)p * 4] : NULL);
        }
    }
    s->shade_cps = cps;
    s->shade_dom = dom;
    s->shade_nprims = nprims;
    s->shade_stride = stride;
}

static int tri_has_shade(const lrt_tri_scene *s) {
    return s->shade_cps || s->shade_slot || s->cubic_cps || s->line_pts;
}

static int tri_kind_compact_shading(int k) {
    return k == TRI_PRIM_RLCURVE || k == TRI_PRIM_FLATCURVE ||
           k == TRI_PRIM_RIBBON || k == TRI_PRIM_RFRIBBON ||
           k == TRI_PRIM_RIBBON3;
}

lrt_result lrt_tri_scene_compact_shading(lrt_tri_scene *s) {
    if (!s || !tri_kind_compact_shading(s->prim_kind))
        return LRT_RESULT_INVALID_ARGUMENT;
    if (s->shade_slot) return LRT_RESULT_OK;
    if (!s->shade_cps) return LRT_RESULT_UNSUPPORTED;
    uint32_t *slot = (uint32_t *)malloc((size_t)s->shade_nprims * sizeof(uint32_t));
    if (!slot) return LRT_RESULT_OUT_OF_MEMORY;
    for (uint32_t p = 0; p < s->shade_nprims; p++) slot[p] = LRT_TRI_NO_HIT;
    const size_t prim_off = (size_t)s->block_stride - 4u * sizeof(uint32_t);
    for (uint32_t b = 0; b < s->block_count; b++) {
        const uint32_t *prim = (const uint32_t *)((const char *)s->blocks +
                                                  (size_t)b * s->block_stride +
                                                  prim_off);
        for (uint32_t lane = 0; lane < 4u; lane++)
            if (prim[lane] < s->shade_nprims) slot[prim[lane]] = b * 4u + lane;
    }
    free(s->shade_cps);
    s->shade_cps = NULL;
    s->shade_slot = slot;
    return LRT_RESULT_OK;
}

/* prim_id's control data: the shade_cps record, or decoded into buf (at least
 * 18 floats) from the leaf of a compacted scene. NULL when unavailable. */
static const float *tri_shade_cp(const lrt_tri_scene *s, uint32_t prim_id,
                                 float buf[18]) {
    if (prim_id >= s->shade_nprims) return NULL;
    if (s->shade_cps) return &s->shade_cps[(size_t)prim_id * s->shade_stride];
    if (s->line_pts) /* two points are p0 r0 p1 r1 */
        return &s->line_pts[(size_t)tri_shared_point(s, prim_id) * 4u];
    if (s->cubic_cps) {
        tri_cubic_point(s, prim_id / s->cubic_n, prim_id % s->cubic_n, buf);
        tri_cubic_point(s, prim_id / s->cubic_n, prim_id % s->cubic_n + 1u, buf + 4);
        return buf;
    }
    if (!s->shade_slot || s->shade_slot[prim_id] == LRT_TRI_NO_HIT) return NULL;
    const uint32_t slot = s->shade_slot[prim_id];
    tri_shade_decode(s->prim_kind,
                     (const char *)s->blocks + (size_t)(slot >> 2) * s->block_stride,
                     (int)(slot & 3u), buf, NULL);
    return buf;
}

/* Shared builder for the 4-point primitives (planar quad / solid tetra). quads =
 * 12*nprims floats (v0 v1 v2 v3 per primitive). prim_kind selects the leaf
 * intersector at query time. */
static lrt_tri_scene *tri_quadlike_scene_build(const float *quads, size_t nprims,
                                               int prim_kind,
                                               const lrt_tri_build_options *opts,
                                               lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!quads || nprims == 0 || nprims > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts)
        o = *opts;
    else
        memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.quads = quads;
    bc.emit_kind = prim_kind;
    bc.block_stride = (uint32_t)sizeof(lrt_quad4);
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *q = &quads[i * 12];
        for (int k = 0; k < 12; k++)
            if (!isfinite(q[k])) bad = 1;
        for (int a = 0; a < 3; a++) {
            float lo = q[a], hi = q[a];
            for (int vtx = 1; vtx < 4; vtx++) {
                float c = q[vtx * 3 + a];
                lo = tri_minf(lo, c);
                hi = tri_maxf(hi, c);
            }
            bc.plo[i * 3 + a] = lo;
            bc.phi[i * 3 + a] = hi;
            bc.cen[i * 3 + a] = 0.5f * (lo + hi);
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, prim_kind, num_threads, err);
    tri_free_aabb_scratch(&bc);
    /* Bilinear patches feed the post-hit shading query (quad/tetra do not — they
     * have a constant/face normal, not a parametric one). */
    tri_build_shade_data(s);
    return s;
}

lrt_tri_scene *lrt_quad_scene_build(const float *quads, size_t nquads,
                                    const lrt_tri_build_options *opts,
                                    lrt_result *err) {
    return tri_quadlike_scene_build(quads, nquads, TRI_PRIM_QUAD, opts, err);
}

lrt_tri_scene *lrt_tetra_scene_build(const float *tetras, size_t ntetras,
                                     const lrt_tri_build_options *opts,
                                     lrt_result *err) {
    return tri_quadlike_scene_build(tetras, ntetras, TRI_PRIM_TETRA, opts, err);
}

lrt_tri_scene *lrt_bilinear_scene_build(const float *corners, size_t npatch,
                                        const lrt_tri_build_options *opts,
                                        lrt_result *err) {
    /* corners = 12*npatch floats q00 q10 q11 q01 (around the patch). Reuses the
     * 4-point leaf + AABB build; only the intersector is bilinear. */
    return tri_quadlike_scene_build(corners, npatch, TRI_PRIM_BILINEAR, opts,
                                    err);
}

/* ---- NURBS -> rational Bézier extraction (build time) -------------------- */
#define TRI_NURBS_MAXDEG 8

/* Bézier decomposition (The NURBS Book, A5.6) of a 1D rational B-spline:
 * n = last CP index, p = degree, U = knots (length n+p+2), Pw = (n+1) homogeneous
 * CPs (4 comp). Writes nb Bézier segments × (p+1) CPs to Qw (caller-sized to
 * (n-p+1)*(p+1)*4). Returns nb. */
static int tri_nurbs_decompose(int n, int p, const float *U, const float *Pw,
                               float *Qw) {
    int m = n + p + 1, a = p, b = p + 1, nb = 0;
    float alphas[TRI_NURBS_MAXDEG + 1];
    for (int i = 0; i <= p; i++)
        for (int c = 0; c < 4; c++) Qw[(i)*4 + c] = Pw[i * 4 + c];
    while (b < m) {
        int i = b;
        while (b < m && U[b + 1] == U[b]) b++;
        int mult = b - i + 1;
        if (mult < p) {
            float numer = U[b] - U[a];
            for (int j = p; j > mult; j--) alphas[j - mult - 1] = numer / (U[a + j] - U[a]);
            int r = p - mult;
            for (int j = 1; j <= r; j++) {
                int save = r - j, s = mult + j;
                for (int kk = p; kk >= s; kk--) {
                    float al = alphas[kk - s];
                    for (int c = 0; c < 4; c++)
                        Qw[(nb * (p + 1) + kk) * 4 + c] =
                            al * Qw[(nb * (p + 1) + kk) * 4 + c] +
                            (1.0f - al) * Qw[(nb * (p + 1) + kk - 1) * 4 + c];
                }
                if (b < m)
                    for (int c = 0; c < 4; c++)
                        Qw[((nb + 1) * (p + 1) + save) * 4 + c] =
                            Qw[(nb * (p + 1) + p) * 4 + c];
            }
        }
        nb++;
        if (b < m) {
            for (int i2 = p - mult; i2 <= p; i2++)
                for (int c = 0; c < 4; c++)
                    Qw[(nb * (p + 1) + i2) * 4 + c] = Pw[(b - p + i2) * 4 + c];
            a = b;
            b++;
        }
    }
    return nb;
}

/* Degree-elevate a 1D Bézier (4-comp CPs) from degree p to q (q >= p). */
static void tri_bez_elevate(const float *in, int p, int q, float *out) {
    float cur[(TRI_NURBS_MAXDEG + 1) * 4], nxt[(TRI_NURBS_MAXDEG + 1) * 4];
    for (int i = 0; i <= p; i++)
        for (int c = 0; c < 4; c++) cur[i * 4 + c] = in[i * 4 + c];
    int d = p;
    while (d < q) {
        for (int c = 0; c < 4; c++) nxt[c] = cur[c];
        for (int i = 1; i <= d; i++) {
            float al = (float)i / (float)(d + 1);
            for (int c = 0; c < 4; c++)
                nxt[i * 4 + c] = al * cur[(i - 1) * 4 + c] + (1.0f - al) * cur[i * 4 + c];
        }
        for (int c = 0; c < 4; c++) nxt[(d + 1) * 4 + c] = cur[d * 4 + c];
        d++;
        for (int i = 0; i <= d; i++)
            for (int c = 0; c < 4; c++) cur[i * 4 + c] = nxt[i * 4 + c];
    }
    for (int i = 0; i <= q; i++)
        for (int c = 0; c < 4; c++) out[i * 4 + c] = cur[i * 4 + c];
}

/* Distinct knot breakpoints in the parameter domain [U[deg], U[ncp]]. */
static int tri_nurbs_breaks(const float *U, int ncp, int deg, float *bp) {
    int cnt = 0;
    float lo = U[deg], hi = U[ncp];
    bp[cnt++] = lo;
    for (int i = deg + 1; i <= ncp; i++)
        if (U[i] > bp[cnt - 1] + 0.0f && U[i] > lo && U[i] <= hi &&
            U[i] != bp[cnt - 1])
            bp[cnt++] = U[i];
    return cnt; /* nb segments = cnt - 1 */
}

lrt_tri_scene *lrt_nurbs_scene_build(const float *net, int nu, int nv,
                                     const float *knots_u, const float *knots_v,
                                     const float *weights, int degu, int degv,
                                     const lrt_tri_build_options *opts,
                                     lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!net || !knots_u || !knots_v || nu < degu || nv < degv || degu < 1 ||
        degv < 1 || degu > TRI_NURBS_MAXDEG || degv > TRI_NURBS_MAXDEG) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    /* The Bézier-extraction scratch is sized from tri_nurbs_breaks(); a valid
     * (non-decreasing, finite) knot vector makes that match tri_nurbs_decompose's
     * segment count. Reject malformed knots up front — otherwise the two
     * disagree and the decompose writes past the scratch (heap overflow). */
    for (int i = 0; i < nu + degu + 1; i++)
        if (!isfinite(knots_u[i]) || !isfinite(knots_u[i + 1]) ||
            knots_u[i + 1] < knots_u[i]) {
            tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
            return NULL;
        }
    for (int i = 0; i < nv + degv + 1; i++)
        if (!isfinite(knots_v[i]) || !isfinite(knots_v[i + 1]) ||
            knots_v[i + 1] < knots_v[i]) {
            tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
            return NULL;
        }
    int ncpu = nu + 1, ncpv = nv + 1;
    /* homogeneous control net Pw[j*ncpu+i] = (w*x,w*y,w*z,w) */
    float *Pw = (float *)malloc((size_t)ncpu * ncpv * 4 * sizeof(float));
    float *bpu = (float *)malloc((size_t)(ncpu + 1) * sizeof(float));
    float *bpv = (float *)malloc((size_t)(ncpv + 1) * sizeof(float));
    if (!Pw || !bpu || !bpv) {
        free(Pw); free(bpu); free(bpv);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0;
    for (int idx = 0; idx < ncpu * ncpv; idx++) {
        float w = weights ? weights[idx] : 1.0f;
        if (!(w > 0.0f)) bad = 1; /* positive weights required (hull bound) */
        for (int k = 0; k < 3; k++) {
            float c = net[idx * 3 + k];
            if (!isfinite(c)) bad = 1;
            Pw[idx * 4 + k] = w * c;
        }
        Pw[idx * 4 + 3] = w;
    }
    if (bad) {
        free(Pw); free(bpu); free(bpv);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    int nbu = tri_nurbs_breaks(knots_u, nu + 1, degu, bpu) - 1;
    int nbv = tri_nurbs_breaks(knots_v, nv + 1, degv, bpv) - 1;
    if (nbu < 1 || nbv < 1) {
        free(Pw); free(bpu); free(bpv);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    size_t npatch = (size_t)nbu * nbv;

    /* u-decompose each v-row -> rowQ[j][su][iu] (4 comp) */
    size_t rowstride = (size_t)nbu * (degu + 1) * 4;
    float *rowQ = (float *)malloc((size_t)ncpv * rowstride * sizeof(float));
    float *rbez = (float *)malloc(npatch * 64 * sizeof(float));
    float *dom = (float *)malloc(npatch * 4 * sizeof(float));
    if (!rowQ || !rbez || !dom) {
        free(Pw); free(bpu); free(bpv); free(rowQ); free(rbez); free(dom);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    for (int j = 0; j < ncpv; j++) {
        int got = tri_nurbs_decompose(nu, degu, knots_u, &Pw[(size_t)j * ncpu * 4],
                                      &rowQ[(size_t)j * rowstride]);
        (void)got;
    }
    /* v-decompose columns -> per-patch native-degree CPs pud[p][(jv*(degu+1)+iu)] */
    size_t pcps = (size_t)(degu + 1) * (degv + 1) * 4;
    float *colPw = (float *)malloc((size_t)ncpv * 4 * sizeof(float));
    float *colQ = (float *)malloc((size_t)nbv * (degv + 1) * 4 * sizeof(float));
    float *pud = (float *)malloc(npatch * pcps * sizeof(float));
    if (!colPw || !colQ || !pud) {
        free(Pw); free(bpu); free(bpv); free(rowQ); free(rbez); free(dom);
        free(colPw); free(colQ); free(pud);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    for (int su = 0; su < nbu; su++)
        for (int iu = 0; iu <= degu; iu++) {
            for (int j = 0; j < ncpv; j++)
                for (int c = 0; c < 4; c++)
                    colPw[j * 4 + c] =
                        rowQ[(size_t)j * rowstride + (su * (degu + 1) + iu) * 4 + c];
            tri_nurbs_decompose(nv, degv, knots_v, colPw, colQ);
            for (int sv = 0; sv < nbv; sv++)
                for (int jv = 0; jv <= degv; jv++)
                    for (int c = 0; c < 4; c++)
                        pud[((size_t)su * nbv + sv) * pcps +
                            (jv * (degu + 1) + iu) * 4 + c] =
                            colQ[(sv * (degv + 1) + jv) * 4 + c];
        }
    /* elevate each native-degree patch to bicubic (3,3) into rbez[p][64] + dom */
    for (int su = 0; su < nbu; su++)
        for (int sv = 0; sv < nbv; sv++) {
            const float *src = &pud[((size_t)su * nbv + sv) * pcps];
            float ueu[4 * (TRI_NURBS_MAXDEG + 1) * 4]; /* (degv+1) rows x 4 u-CPs */
            /* A: elevate u of each v-row degu->3 */
            for (int jv = 0; jv <= degv; jv++) {
                float row[(TRI_NURBS_MAXDEG + 1) * 4], er[4 * 4];
                for (int iu = 0; iu <= degu; iu++)
                    for (int c = 0; c < 4; c++)
                        row[iu * 4 + c] = src[(jv * (degu + 1) + iu) * 4 + c];
                tri_bez_elevate(row, degu, 3, er);
                for (int i = 0; i < 4; i++)
                    for (int c = 0; c < 4; c++) ueu[(jv * 4 + i) * 4 + c] = er[i * 4 + c];
            }
            /* B: elevate v of each u-col degv->3 into the final bicubic */
            float *out = &rbez[((size_t)su * nbv + sv) * 64];
            for (int i = 0; i < 4; i++) {
                float col[(TRI_NURBS_MAXDEG + 1) * 4], ec[4 * 4];
                for (int jv = 0; jv <= degv; jv++)
                    for (int c = 0; c < 4; c++)
                        col[jv * 4 + c] = ueu[(jv * 4 + i) * 4 + c];
                tri_bez_elevate(col, degv, 3, ec);
                for (int j = 0; j < 4; j++)
                    for (int c = 0; c < 4; c++)
                        out[(j * 4 + i) * 4 + c] = ec[j * 4 + c];
            }
            float *dm = &dom[((size_t)su * nbv + sv) * 4];
            dm[0] = bpu[su]; dm[1] = bpu[su + 1];
            dm[2] = bpv[sv]; dm[3] = bpv[sv + 1];
        }

    free(Pw); free(bpu); free(bpv); free(rowQ); free(colPw); free(colQ); free(pud);

    lrt_tri_build_options o;
    if (opts) o = *opts; else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : 8u;
    if (max_leaf > 15u) max_leaf = 15u;
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = npatch;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.rbez_cps = rbez;
    bc.rbez_dom = dom;
    bc.emit_kind = TRI_PRIM_RBEZPATCH;
    bc.block_stride = (uint32_t)sizeof(lrt_rbezpatch4);
    if (tri_alloc_aabb_scratch(&bc, npatch)) {
        free(rbez); free(dom);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    for (size_t i = 0; i < npatch; i++) {
        const float *cp = &rbez[i * 64];
        float lo[3], hi[3];
        for (int a = 0; a < 3; a++) {
            lo[a] = tri_box_div_lo(cp[a], cp[3]);
            hi[a] = tri_box_div_hi(cp[a], cp[3]);
        }
        for (int k = 1; k < 16; k++) {
            for (int a = 0; a < 3; a++) {
                float pl = tri_box_div_lo(cp[k * 4 + a], cp[k * 4 + 3]);
                float ph = tri_box_div_hi(cp[k * 4 + a], cp[k * 4 + 3]);
                if (pl < lo[a]) lo[a] = pl;
                if (ph > hi[a]) hi[a] = ph;
            }
        }
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = lo[a];
            bc.phi[i * 3 + a] = hi[a];
            bc.cen[i * 3 + a] = 0.5f * (lo[a] + hi[a]);
        }
        bc.indices[i] = (uint32_t)i;
    }
    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, npatch, TRI_PRIM_RBEZPATCH, num_threads, err);
    tri_free_aabb_scratch(&bc);
    free(rbez);
    free(dom);
    tri_build_shade_data(s); /* per-prim shade CPs from the rbez leaves */
    return s;
}

lrt_tri_scene *lrt_trimnurbs_scene_build(
    const float *net, int nu, int nv, const float *knots_u,
    const float *knots_v, const float *weights, int degu, int degv,
    const float *trim_pts, const uint32_t *loop_lengths, int nloops,
    const lrt_tri_build_options *opts, lrt_result *err) {
    if (nloops < 0 || (nloops > 0 && (!trim_pts || !loop_lengths))) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_scene *s = lrt_nurbs_scene_build(net, nu, nv, knots_u, knots_v,
                                             weights, degu, degv, opts, err);
    if (!s) return NULL;
    if (nloops > 0) {
        uint32_t npts = 0;
        for (int L = 0; L < nloops; L++) npts += loop_lengths[L];
        uint32_t *off = (uint32_t *)malloc((size_t)(nloops + 1) * sizeof(uint32_t));
        float *pts = (float *)malloc((size_t)npts * 2 * sizeof(float));
        if (!off || !pts) {
            free(off);
            free(pts);
            lrt_tri_scene_free(s);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        uint32_t acc = 0;
        for (int L = 0; L < nloops; L++) {
            off[L] = acc;
            acc += loop_lengths[L];
        }
        off[nloops] = acc;
        memcpy(pts, trim_pts, (size_t)npts * 2 * sizeof(float));
        s->trim_loop_off = off;
        s->trim_pts = pts;
        s->trim_nloops = (uint32_t)nloops;
    }
    s->prim_kind = TRI_PRIM_TRIMNURBS; /* same rbez leaf; adds the trim gate */
    return s;
}

/* ---- cubic-Bezier trim loops: flatten to polylines at build time ---------- */
#define TRI_TRIMBEZ_MAXDEPTH 12

/* Flatness test for a 2D cubic (8 floats: 4 (u,v) CPs): both interior CPs within
 * `tol` of the chord c0->c3. */
static int tri_bez2_flat(const float c[8], float tol) {
    float ax = c[6] - c[0], ay = c[7] - c[1]; /* chord c0->c3 */
    float L = ax * ax + ay * ay;
    for (int k = 1; k <= 2; k++) {
        float wx = c[k * 2 + 0] - c[0], wy = c[k * 2 + 1] - c[1];
        float d2;
        if (L > 1e-20f) {
            float cr = wx * ay - wy * ax; /* 2*area of (chord, w) */
            d2 = (cr * cr) / L;           /* squared perpendicular distance */
        } else {
            d2 = wx * wx + wy * wy; /* degenerate chord: distance from c0 */
        }
        if (d2 > tol * tol) return 0;
    }
    return 1;
}

/* de Casteljau split of a 2D cubic at t=0.5 (mirror of tri_bez_split3). */
static void tri_bez2_split(const float c[8], float L[8], float R[8]) {
    for (int k = 0; k < 2; k++) {
        float p0 = c[k], p1 = c[2 + k], p2 = c[4 + k], p3 = c[6 + k];
        float ab = 0.5f * (p0 + p1), bc = 0.5f * (p1 + p2), cd = 0.5f * (p2 + p3);
        float abc = 0.5f * (ab + bc), bcd = 0.5f * (bc + cd);
        float abcd = 0.5f * (abc + bcd);
        L[k] = p0; L[2 + k] = ab; L[4 + k] = abc; L[6 + k] = abcd;
        R[k] = abcd; R[2 + k] = bcd; R[4 + k] = cd; R[6 + k] = p3;
    }
}

/* Emit the start point + interior split points of a 2D cubic (NOT the end, so a
 * loop's shared joints aren't duplicated). out==NULL => only count into *n. */
static void tri_bez2_emit(const float c[8], float tol, int depth, float *out,
                          size_t *n, size_t cap) {
    if (depth >= TRI_TRIMBEZ_MAXDEPTH || tri_bez2_flat(c, tol)) {
        if (out && *n < cap) {
            out[*n * 2 + 0] = c[0];
            out[*n * 2 + 1] = c[1];
        }
        (*n)++;
        return;
    }
    float Lh[8], Rh[8];
    tri_bez2_split(c, Lh, Rh);
    tri_bez2_emit(Lh, tol, depth + 1, out, n, cap);
    tri_bez2_emit(Rh, tol, depth + 1, out, n, cap);
}

lrt_tri_scene *lrt_trimnurbs_bezier_scene_build(
    const float *net, int nu, int nv, const float *knots_u,
    const float *knots_v, const float *weights, int degu, int degv,
    const float *trim_bez, const uint32_t *seg_counts, int nloops, float tol,
    const lrt_tri_build_options *opts, lrt_result *err) {
    if (nloops < 0 || (nloops > 0 && (!trim_bez || !seg_counts || tol <= 0.0f))) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    if (nloops == 0)
        return lrt_trimnurbs_scene_build(net, nu, nv, knots_u, knots_v, weights,
                                         degu, degv, NULL, NULL, 0, opts, err);

    /* Pass 1: count flattened points per loop. */
    uint32_t *loop_len = (uint32_t *)malloc((size_t)nloops * sizeof(uint32_t));
    if (!loop_len) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    size_t npts = 0, seg = 0;
    for (int L = 0; L < nloops; L++) {
        if (seg_counts[L] < 1u) {
            free(loop_len);
            tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
            return NULL;
        }
        size_t before = npts;
        for (uint32_t e = 0; e < seg_counts[L]; e++, seg++)
            tri_bez2_emit(&trim_bez[seg * 8], tol, 0, NULL, &npts, 0);
        loop_len[L] = (uint32_t)(npts - before);
    }
    if (npts == 0 || npts > 0x3FFFFFFFu) {
        free(loop_len);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }

    /* Pass 2: fill the polyline. */
    float *pts = (float *)malloc(npts * 2 * sizeof(float));
    if (!pts) {
        free(loop_len);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    size_t w = 0;
    seg = 0;
    for (int L = 0; L < nloops; L++)
        for (uint32_t e = 0; e < seg_counts[L]; e++, seg++)
            tri_bez2_emit(&trim_bez[seg * 8], tol, 0, pts, &w, npts);

    lrt_tri_scene *s = lrt_trimnurbs_scene_build(net, nu, nv, knots_u, knots_v,
                                                 weights, degu, degv, pts,
                                                 loop_len, nloops, opts, err);
    free(pts);
    free(loop_len);
    return s;
}

lrt_tri_scene *lrt_bezpatch_scene_build(const float *cps, size_t npatch,
                                        const lrt_tri_build_options *opts,
                                        lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!cps || npatch == 0 || npatch > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts)
        o = *opts;
    else
        memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : 8u;
    if (max_leaf > 15u) max_leaf = 15u; /* big leaf blocks: keep leaves small */

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = npatch;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.bezpatch_cps = cps;
    bc.emit_kind = TRI_PRIM_BEZPATCH;
    bc.block_stride = (uint32_t)sizeof(lrt_bezpatch4);
    if (tri_alloc_aabb_scratch(&bc, npatch)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0;
    for (size_t i = 0; i < npatch; i++) {
        const float *cp = &cps[i * 48];
        float lo[3], hi[3];
        for (int a = 0; a < 3; a++) {
            lo[a] = cp[a];
            hi[a] = cp[a];
        }
        for (int k = 0; k < 16; k++)
            for (int a = 0; a < 3; a++) {
                float c = cp[k * 3 + a];
                if (!isfinite(c)) bad = 1;
                if (c < lo[a]) lo[a] = c;
                if (c > hi[a]) hi[a] = c;
            }
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = lo[a];
            bc.phi[i * 3 + a] = hi[a];
            bc.cen[i * 3 + a] = 0.5f * (lo[a] + hi[a]);
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, npatch, TRI_PRIM_BEZPATCH, num_threads, err);
    tri_free_aabb_scratch(&bc);
    tri_build_shade_data(s); /* per-prim shade CPs from the bezpatch leaves */
    return s;
}

lrt_result lrt_tri_surface_normal(const lrt_tri_scene *s, uint32_t prim_id,
                                  float u, float v, float P_out[3],
                                  float Ng_out[3], float dPdu_out[3],
                                  float dPdv_out[3]) {
    if (!s) return LRT_RESULT_INVALID_ARGUMENT;
    int k = s->prim_kind;
    if (k != TRI_PRIM_BILINEAR && k != TRI_PRIM_BEZPATCH &&
        k != TRI_PRIM_RBEZPATCH && k != TRI_PRIM_TRIMNURBS)
        return LRT_RESULT_INVALID_ARGUMENT;
    /* shade_cps is NULL for a deserialized/mmapped scene (the aux control data
     * is not part of the LRTS blob); report that before the range check, since
     * shade_nprims is also 0 there. */
    if (!s->shade_cps) return LRT_RESULT_UNSUPPORTED;
    if (prim_id >= s->shade_nprims) return LRT_RESULT_INVALID_ARGUMENT;

    const float *cp = &s->shade_cps[(size_t)prim_id * s->shade_stride];
    float P[3], dPdu[3], dPdv[3];

    if (k == TRI_PRIM_BILINEAR) {
        /* corners q00 q10 q11 q01; P is the bilinear map, partials analytic. */
        const float *q00 = cp, *q10 = cp + 3, *q11 = cp + 6, *q01 = cp + 9;
        float u1 = 1.0f - u, v1 = 1.0f - v;
        for (int a = 0; a < 3; a++) {
            P[a] = u1 * v1 * q00[a] + u * v1 * q10[a] + u * v * q11[a] +
                   u1 * v * q01[a];
            dPdu[a] = v1 * (q10[a] - q00[a]) + v * (q11[a] - q01[a]);
            dPdv[a] = u1 * (q01[a] - q00[a]) + u * (q11[a] - q10[a]);
        }
    } else if (k == TRI_PRIM_BEZPATCH) {
        tri_bezpatch_eval(cp, u, v, P, dPdu, dPdv); /* (u,v) already local */
    } else {
        /* RBEZPATCH / TRIMNURBS: (u,v) is GLOBAL; remap to the patch's local
         * [0,1]^2, then rescale the local tangents back to the global params so
         * dPdu/dPdv match the reported u,v (Ng direction is scale-invariant). */
        const float *dom = &s->shade_dom[(size_t)prim_id * 4];
        float du = dom[1] - dom[0], dv = dom[3] - dom[2];
        float idu = du != 0.0f ? 1.0f / du : 0.0f;
        float idv = dv != 0.0f ? 1.0f / dv : 0.0f;
        float lu = (u - dom[0]) * idu, lv = (v - dom[2]) * idv;
        lu = lu < 0.0f ? 0.0f : (lu > 1.0f ? 1.0f : lu);
        lv = lv < 0.0f ? 0.0f : (lv > 1.0f ? 1.0f : lv);
        float du_loc[3], dv_loc[3];
        tri_rbezpatch_eval(cp, lu, lv, P, du_loc, dv_loc);
        for (int a = 0; a < 3; a++) {
            dPdu[a] = du_loc[a] * idu;
            dPdv[a] = dv_loc[a] * idv;
        }
    }

    if (P_out) {
        P_out[0] = P[0]; P_out[1] = P[1]; P_out[2] = P[2];
    }
    if (dPdu_out) {
        dPdu_out[0] = dPdu[0]; dPdu_out[1] = dPdu[1]; dPdu_out[2] = dPdu[2];
    }
    if (dPdv_out) {
        dPdv_out[0] = dPdv[0]; dPdv_out[1] = dPdv[1]; dPdv_out[2] = dPdv[2];
    }
    if (Ng_out) {
        Ng_out[0] = dPdu[1] * dPdv[2] - dPdu[2] * dPdv[1];
        Ng_out[1] = dPdu[2] * dPdv[0] - dPdu[0] * dPdv[2];
        Ng_out[2] = dPdu[0] * dPdv[1] - dPdu[1] * dPdv[0];
    }
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_curve_frame(const lrt_tri_scene *s, uint32_t prim_id, float u,
                               float C_out[3], float T_out[3], float *r_out) {
    if (!s) return LRT_RESULT_INVALID_ARGUMENT;
    int k = s->prim_kind;
    /* Only the linear curves report a clean global segment parameter u. The
     * cubic-Bezier path pre-subdivides at build time and reports u local to the
     * unrecorded sub-arc, so it cannot be reconstructed here. */
    if (k != TRI_PRIM_RLCURVE && k != TRI_PRIM_FLATCURVE &&
        k != TRI_PRIM_CUBICSPAN && k != TRI_PRIM_RLSHARED)
        return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_has_shade(s)) return LRT_RESULT_UNSUPPORTED;

    /* linear segment (stride 8: p0[3] r0 p1[3] r1): C/r interpolate p0->p1, the
     * tangent is the chord. */
    float shade_buf[18];
    const float *cp = tri_shade_cp(s, prim_id, shade_buf);
    if (!cp) return LRT_RESULT_INVALID_ARGUMENT;
    const float *p0 = cp, *p1 = cp + 4;
    float r0 = cp[3], r1 = cp[7];
    float C[3], T[3], r;
    for (int a = 0; a < 3; a++) {
        C[a] = p0[a] + u * (p1[a] - p0[a]);
        T[a] = p1[a] - p0[a];
    }
    r = r0 + u * (r1 - r0);
    if (C_out) {
        C_out[0] = C[0]; C_out[1] = C[1]; C_out[2] = C[2];
    }
    if (T_out) {
        T_out[0] = T[0]; T_out[1] = T[1]; T_out[2] = T[2];
    }
    if (r_out) *r_out = r;
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_curve_segment(const lrt_tri_scene *s, uint32_t prim_id,
                                 float p0[3], float p1[3], float *r0,
                                 float *r1) {
    if (!s || (s->prim_kind != TRI_PRIM_RLCURVE &&
               s->prim_kind != TRI_PRIM_CUBICSPAN &&
               s->prim_kind != TRI_PRIM_RLSHARED &&
               s->prim_kind != TRI_PRIM_FLATCURVE))
        return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_has_shade(s)) return LRT_RESULT_UNSUPPORTED;
    float shade_buf[18];
    const float *cp = tri_shade_cp(s, prim_id, shade_buf);
    if (!cp) return LRT_RESULT_INVALID_ARGUMENT;
    if (p0) memcpy(p0, cp, 3 * sizeof(float));
    if (p1) memcpy(p1, cp + 4, 3 * sizeof(float));
    if (r0) *r0 = cp[3];
    if (r1) *r1 = cp[7];
    return LRT_RESULT_OK;
}

static inline void tri_vcross3(const float a[3], const float b[3],
                               float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

lrt_result lrt_tri_ribbon_frame(const lrt_tri_scene *s, uint32_t prim_id,
                                float u, float v, float P_out[3],
                                float Ng_out[3], float dPdu_out[3],
                                float dPdv_out[3]) {
    if (!s) return LRT_RESULT_INVALID_ARGUMENT;
    int k = s->prim_kind;
    if (k != TRI_PRIM_RIBBON && k != TRI_PRIM_RFRIBBON &&
        k != TRI_PRIM_RIBBON3)
        return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_has_shade(s)) return LRT_RESULT_UNSUPPORTED;
    float shade_buf[18];
    const float *cp = tri_shade_cp(s, prim_id, shade_buf);
    if (!cp) return LRT_RESULT_INVALID_ARGUMENT;

    float P[3], dPdu[3], dPdv[3], Ng[3];
    if (k == TRI_PRIM_RIBBON || k == TRI_PRIM_RIBBON3) {
        /* stride 15 (quadratic) / 18 (cubic): p0..pn, w0, w1, each xyz. */
        int n = k == TRI_PRIM_RIBBON ? 3 : 4;
        const float *w0 = cp + n * 3, *w1 = w0 + 3;
        float vs = 2.0f * v - 1.0f;
        float C[3], Cp[3], w[3], dw[3];
        for (int a = 0; a < 3; a++) {
            /* The stored points are Bezier control points: evaluate the
             * Bernstein basis and its derivative in u. */
            C[a] = 0.0f;
            Cp[a] = 0.0f;
            w[a] = w0[a] + u * (w1[a] - w0[a]);
            dw[a] = w1[a] - w0[a];
        }
        if (n == 3) {
            float u1 = 1.0f - u;
            float b[3] = {u1 * u1, 2.0f * u1 * u, u * u};
            float db[3] = {-2.0f * u1, 2.0f * (u1 - u), 2.0f * u};
            for (int a = 0; a < 3; a++)
                for (int j = 0; j < 3; j++) {
                    C[a] += b[j] * cp[j * 3 + a];
                    Cp[a] += db[j] * cp[j * 3 + a];
                }
        } else {
            float u1 = 1.0f - u;
            float b[4] = {u1 * u1 * u1, 3.0f * u1 * u1 * u, 3.0f * u1 * u * u,
                          u * u * u};
            float db[4] = {-3.0f * u1 * u1, 3.0f * u1 * (u1 - 2.0f * u),
                           3.0f * u * (2.0f * u1 - u), 3.0f * u * u};
            for (int a = 0; a < 3; a++)
                for (int j = 0; j < 4; j++) {
                    C[a] += b[j] * cp[j * 3 + a];
                    Cp[a] += db[j] * cp[j * 3 + a];
                }
        }
        for (int a = 0; a < 3; a++) {
            P[a] = C[a] + vs * w[a];
            dPdu[a] = Cp[a] + vs * dw[a];
            dPdv[a] = w[a];
        }
        tri_vcross3(dPdu, dPdv, Ng);
        float nl = sqrtf(Ng[0] * Ng[0] + Ng[1] * Ng[1] + Ng[2] * Ng[2]);
        if (nl > 1e-20f) {
            for (int a = 0; a < 3; a++) Ng[a] /= nl;
        } else {
            Ng[0] = Ng[1] = Ng[2] = 0.0f;
        }
    } else {
        /* ray-facing: stride 11: p0 p1 p2 r0 r1. */
        const float *r = cp + 9;
        float u1 = 1.0f - u;
        float b[3] = {u1 * u1, 2.0f * u1 * u, u * u};
        float db[3] = {-2.0f * u1, 2.0f * (u1 - u), 2.0f * u};
        float Cpp[3];
        for (int a = 0; a < 3; a++) {
            P[a] = 0.0f;
            dPdu[a] = 0.0f;
            for (int j = 0; j < 3; j++) {
                P[a] += b[j] * cp[j * 3 + a];
                dPdu[a] += db[j] * cp[j * 3 + a];
            }
            /* second derivative of the quadratic, for the binormal */
            Cpp[a] = 2.0f * (cp[6 + a] - 2.0f * cp[3 + a] + cp[a]);
        }
        float rr = r[0] + u * (r[1] - r[0]);
        dPdv[0] = rr;
        dPdv[1] = dPdv[2] = 0.0f;
        tri_vcross3(dPdu, Cpp, Ng);
        float nl = sqrtf(Ng[0] * Ng[0] + Ng[1] * Ng[1] + Ng[2] * Ng[2]);
        if (nl > 1e-20f) {
            for (int a = 0; a < 3; a++) Ng[a] /= nl;
        } else {
            Ng[0] = Ng[1] = Ng[2] = 0.0f;
        }
    }
    if (P_out) {
        P_out[0] = P[0]; P_out[1] = P[1]; P_out[2] = P[2];
    }
    if (Ng_out) {
        Ng_out[0] = Ng[0]; Ng_out[1] = Ng[1]; Ng_out[2] = Ng[2];
    }
    if (dPdu_out) {
        dPdu_out[0] = dPdu[0]; dPdu_out[1] = dPdu[1]; dPdu_out[2] = dPdu[2];
    }
    if (dPdv_out) {
        dPdv_out[0] = dPdv[0]; dPdv_out[1] = dPdv[1]; dPdv_out[2] = dPdv[2];
    }
    return LRT_RESULT_OK;
}

static int tri_is_surface_kind(int k) {
    return k == TRI_PRIM_BILINEAR || k == TRI_PRIM_BEZPATCH ||
           k == TRI_PRIM_RBEZPATCH || k == TRI_PRIM_TRIMNURBS;
}

size_t lrt_tri_surface_tessellate_bound(const lrt_tri_scene *s, uint32_t segu,
                                        uint32_t segv) {
    if (!s || segu == 0 || segv == 0 || !s->shade_cps ||
        !tri_is_surface_kind(s->prim_kind))
        return 0;
    return (size_t)s->shade_nprims * segu * segv * 2u;
}

lrt_result lrt_tri_surface_tessellate(const lrt_tri_scene *s, uint32_t segu,
                                      uint32_t segv, float *pos, float *nrm,
                                      float *uv, size_t cap, size_t *ntris_out) {
    if (ntris_out) *ntris_out = 0;
    if (!s || segu == 0 || segv == 0) return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_is_surface_kind(s->prim_kind)) return LRT_RESULT_INVALID_ARGUMENT;
    if (!s->shade_cps) return LRT_RESULT_UNSUPPORTED;
    const int trimmed = (s->prim_kind == TRI_PRIM_TRIMNURBS);
    const int has_dom = (s->shade_stride == 64); /* NURBS: per-patch (u,v) domain */
    size_t written = 0, total = 0;
    for (uint32_t p = 0; p < s->shade_nprims; p++) {
        float umin = 0.0f, umax = 1.0f, vmin = 0.0f, vmax = 1.0f;
        if (has_dom) {
            const float *d = &s->shade_dom[(size_t)p * 4];
            umin = d[0]; umax = d[1]; vmin = d[2]; vmax = d[3];
        }
        for (uint32_t j = 0; j < segv; j++) {
            for (uint32_t i = 0; i < segu; i++) {
                float u0 = umin + (umax - umin) * (float)i / (float)segu;
                float u1 = umin + (umax - umin) * (float)(i + 1) / (float)segu;
                float v0 = vmin + (vmax - vmin) * (float)j / (float)segv;
                float v1 = vmin + (vmax - vmin) * (float)(j + 1) / (float)segv;
                if (trimmed &&
                    !tri_trim_inside(s->trim_loop_off, s->trim_pts,
                                     s->trim_nloops, 0.5f * (u0 + u1),
                                     0.5f * (v0 + v1)))
                    continue;
                float gu[4] = {u0, u1, u1, u0}, gv[4] = {v0, v0, v1, v1};
                float P[4][3], N[4][3];
                for (int c = 0; c < 4; c++)
                    lrt_tri_surface_normal(s, p, gu[c], gv[c], P[c], N[c], NULL,
                                           NULL);
                /* cell -> 2 triangles (0,1,2) and (0,2,3), CCW in (u,v) */
                static const int idx[2][3] = {{0, 1, 2}, {0, 2, 3}};
                for (int t = 0; t < 2; t++) {
                    if (written < cap) {
                        for (int c = 0; c < 3; c++) {
                            int w = idx[t][c];
                            size_t vert = written * 3 + (size_t)c;
                            if (pos) {
                                pos[vert * 3 + 0] = P[w][0];
                                pos[vert * 3 + 1] = P[w][1];
                                pos[vert * 3 + 2] = P[w][2];
                            }
                            if (nrm) {
                                nrm[vert * 3 + 0] = N[w][0];
                                nrm[vert * 3 + 1] = N[w][1];
                                nrm[vert * 3 + 2] = N[w][2];
                            }
                            if (uv) {
                                uv[vert * 2 + 0] = gu[w];
                                uv[vert * 2 + 1] = gv[w];
                            }
                        }
                        written++;
                    }
                    total++;
                }
            }
        }
    }
    if (ntris_out) *ntris_out = total;
    return LRT_RESULT_OK;
}

void lrt_tri_surface_tessellate_indexed_bound(const lrt_tri_scene *s,
                                              uint32_t segu, uint32_t segv,
                                              size_t *nverts, size_t *nindices) {
    size_t nv = 0, ni = 0;
    if (s && segu > 0 && segv > 0 && s->shade_cps &&
        tri_is_surface_kind(s->prim_kind)) {
        nv = (size_t)s->shade_nprims * (segu + 1) * (segv + 1);
        ni = (size_t)s->shade_nprims * segu * segv * 6u;
    }
    if (nverts) *nverts = nv;
    if (nindices) *nindices = ni;
}

lrt_result lrt_tri_surface_tessellate_indexed(
    const lrt_tri_scene *s, uint32_t segu, uint32_t segv, float *pos, float *nrm,
    float *uv, size_t vcap, uint32_t *indices, size_t icap, size_t *nverts_out,
    size_t *nidx_out) {
    if (nverts_out) *nverts_out = 0;
    if (nidx_out) *nidx_out = 0;
    if (!s || segu == 0 || segv == 0) return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_is_surface_kind(s->prim_kind)) return LRT_RESULT_INVALID_ARGUMENT;
    if (!s->shade_cps) return LRT_RESULT_UNSUPPORTED;
    const int trimmed = (s->prim_kind == TRI_PRIM_TRIMNURBS);
    const int has_dom = (s->shade_stride == 64);
    const uint32_t gw = segu + 1, gh = segv + 1; /* grid dims per patch */
    const size_t per = (size_t)gw * gh;          /* verts per patch */
    size_t vtotal = (size_t)s->shade_nprims * per, itotal = 0;

    /* Vertex pass: a full (gw x gh) grid per patch (even trimmed — unreferenced
     * verts are harmless and keep the index math trivial). */
    for (uint32_t p = 0; p < s->shade_nprims; p++) {
        float umin = 0, umax = 1, vmin = 0, vmax = 1;
        if (has_dom) {
            const float *d = &s->shade_dom[(size_t)p * 4];
            umin = d[0]; umax = d[1]; vmin = d[2]; vmax = d[3];
        }
        for (uint32_t j = 0; j < gh; j++)
            for (uint32_t i = 0; i < gw; i++) {
                size_t vi = (size_t)p * per + (size_t)j * gw + i;
                if (vi >= vcap) continue;
                float u = umin + (umax - umin) * (float)i / (float)segu;
                float v = vmin + (vmax - vmin) * (float)j / (float)segv;
                float P[3], N[3];
                lrt_tri_surface_normal(s, p, u, v, P, N, NULL, NULL);
                if (pos) {
                    pos[vi * 3 + 0] = P[0]; pos[vi * 3 + 1] = P[1]; pos[vi * 3 + 2] = P[2];
                }
                if (nrm) {
                    nrm[vi * 3 + 0] = N[0]; nrm[vi * 3 + 1] = N[1]; nrm[vi * 3 + 2] = N[2];
                }
                if (uv) {
                    uv[vi * 2 + 0] = u; uv[vi * 2 + 1] = v;
                }
            }
    }

    /* Index pass: 2 triangles per (kept) cell, into the patch's vertex grid. */
    for (uint32_t p = 0; p < s->shade_nprims; p++) {
        float umin = 0, umax = 1, vmin = 0, vmax = 1;
        if (has_dom) {
            const float *d = &s->shade_dom[(size_t)p * 4];
            umin = d[0]; umax = d[1]; vmin = d[2]; vmax = d[3];
        }
        size_t base = (size_t)p * per;
        for (uint32_t j = 0; j < segv; j++)
            for (uint32_t i = 0; i < segu; i++) {
                if (trimmed) {
                    float uc = umin + (umax - umin) * ((float)i + 0.5f) / segu;
                    float vc = vmin + (vmax - vmin) * ((float)j + 0.5f) / segv;
                    if (!tri_trim_inside(s->trim_loop_off, s->trim_pts,
                                         s->trim_nloops, uc, vc))
                        continue;
                }
                uint32_t v00 = (uint32_t)(base + (size_t)j * gw + i);
                uint32_t v10 = v00 + 1, v01 = v00 + gw, v11 = v01 + 1;
                uint32_t tri[6] = {v00, v10, v11, v00, v11, v01};
                if (indices && itotal + 6 <= icap)
                    for (int k = 0; k < 6; k++) indices[itotal + k] = tri[k];
                itotal += 6;
            }
    }
    if (nverts_out) *nverts_out = vtotal;
    if (nidx_out) *nidx_out = itotal;
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_surface_project(const lrt_tri_scene *s, uint32_t prim_id,
                                   const float Q[3], float *u_out, float *v_out,
                                   float P_out[3]) {
    if (!s || !Q) return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_is_surface_kind(s->prim_kind)) return LRT_RESULT_INVALID_ARGUMENT;
    if (!s->shade_cps) return LRT_RESULT_UNSUPPORTED;
    if (prim_id >= s->shade_nprims) return LRT_RESULT_INVALID_ARGUMENT;
    float umin = 0, umax = 1, vmin = 0, vmax = 1;
    if (s->shade_stride == 64) {
        const float *d = &s->shade_dom[(size_t)prim_id * 4];
        umin = d[0]; umax = d[1]; vmin = d[2]; vmax = d[3];
    }
    /* Gauss-Newton minimization of 0.5*|S(u,v)-Q|^2 (uses only first
     * derivatives, which lrt_tri_surface_normal supplies), from several starts
     * to dodge local minima on wavy patches; keep the closest foot. */
    const float starts[5][2] = {{0.5f, 0.5f}, {0.1f, 0.1f},
                                {0.9f, 0.1f}, {0.9f, 0.9f}, {0.1f, 0.9f}};
    float best_d2 = TRI_INF_F, bu = 0.5f, bv = 0.5f, bP[3] = {0, 0, 0};
    for (int st = 0; st < 5; st++) {
        float u = umin + (umax - umin) * starts[st][0];
        float v = vmin + (vmax - vmin) * starts[st][1];
        float P[3] = {0, 0, 0}, du[3], dv[3];
        for (int it = 0; it < 24; it++) {
            lrt_tri_surface_normal(s, prim_id, u, v, P, NULL, du, dv);
            float r[3] = {P[0] - Q[0], P[1] - Q[1], P[2] - Q[2]};
            float a = du[0] * du[0] + du[1] * du[1] + du[2] * du[2];
            float b = du[0] * dv[0] + du[1] * dv[1] + du[2] * dv[2];
            float c = dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2];
            float g0 = du[0] * r[0] + du[1] * r[1] + du[2] * r[2];
            float g1 = dv[0] * r[0] + dv[1] * r[1] + dv[2] * r[2];
            float det = a * c - b * b;
            if (!(fabsf(det) > 1e-20f)) break; /* degenerate Jacobian */
            float dU = (c * g0 - b * g1) / det;
            float dV = (a * g1 - b * g0) / det;
            u -= dU;
            v -= dV;
            u = u < umin ? umin : (u > umax ? umax : u);
            v = v < vmin ? vmin : (v > vmax ? vmax : v);
            if (fabsf(dU) + fabsf(dV) < 1e-7f) break;
        }
        lrt_tri_surface_normal(s, prim_id, u, v, P, NULL, NULL, NULL);
        float d2 = (P[0] - Q[0]) * (P[0] - Q[0]) + (P[1] - Q[1]) * (P[1] - Q[1]) +
                   (P[2] - Q[2]) * (P[2] - Q[2]);
        if (d2 < best_d2) {
            best_d2 = d2;
            bu = u; bv = v;
            bP[0] = P[0]; bP[1] = P[1]; bP[2] = P[2];
        }
    }
    if (u_out) *u_out = bu;
    if (v_out) *v_out = bv;
    if (P_out) {
        P_out[0] = bP[0]; P_out[1] = bP[1]; P_out[2] = bP[2];
    }
    return LRT_RESULT_OK;
}

size_t lrt_tri_curve_tessellate_bound(const lrt_tri_scene *s, uint32_t nsides) {
    if (!s || nsides < 3 ||
        (!tri_has_shade(s)) ||
        (s->prim_kind != TRI_PRIM_RLCURVE && s->prim_kind != TRI_PRIM_CUBICSPAN &&
         s->prim_kind != TRI_PRIM_RLSHARED))
        return 0;
    return (size_t)s->shade_nprims * nsides * 2u;
}

static lrt_result lrt_tri_curve_tessellate_range_impl(
    const lrt_tri_scene *s, uint32_t nsides, size_t first, float *pos,
    float *nrm, size_t cap, size_t *total_out, size_t *written_out) {
    if (total_out) *total_out = 0;
    if (written_out) *written_out = 0;
    if (!s || nsides < 3) return LRT_RESULT_INVALID_ARGUMENT;
    /* Round-linear only: each segment is a well-defined tapered tube. Flat
     * curves are view-dependent ribbons (no static mesh) and the Bezier hit u is
     * sub-arc-local — both rejected. */
    if (s->prim_kind != TRI_PRIM_RLCURVE && s->prim_kind != TRI_PRIM_CUBICSPAN &&
         s->prim_kind != TRI_PRIM_RLSHARED)
        return LRT_RESULT_INVALID_ARGUMENT;
    if (!tri_has_shade(s)) return LRT_RESULT_UNSUPPORTED;
    const float k2pi = 6.28318530717958648f;
    size_t written = 0, total = 0;
    for (uint32_t p = 0; p < s->shade_nprims; p++) {
        float shade_buf[18];
        const float *cp = tri_shade_cp(s, p, shade_buf);
        if (!cp) continue;
        float p0[3] = {cp[0], cp[1], cp[2]}, r0 = cp[3];
        float p1[3] = {cp[4], cp[5], cp[6]}, r1 = cp[7];
        float ax[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        float L = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
        if (L < 1e-12f) continue; /* degenerate segment */
        float ah[3] = {ax[0] / L, ax[1] / L, ax[2] / L};
        /* an orthonormal frame (e1,e2) perpendicular to the axis */
        float up[3] = {0, 0, 0};
        int mn = (fabsf(ah[0]) < fabsf(ah[1]))
                     ? (fabsf(ah[0]) < fabsf(ah[2]) ? 0 : 2)
                     : (fabsf(ah[1]) < fabsf(ah[2]) ? 1 : 2);
        up[mn] = 1.0f;
        float e1[3] = {ah[1] * up[2] - ah[2] * up[1],
                       ah[2] * up[0] - ah[0] * up[2],
                       ah[0] * up[1] - ah[1] * up[0]};
        float e1l = sqrtf(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]);
        for (int a = 0; a < 3; a++) e1[a] /= e1l;
        float e2[3] = {ah[1] * e1[2] - ah[2] * e1[1],
                       ah[2] * e1[0] - ah[0] * e1[2],
                       ah[0] * e1[1] - ah[1] * e1[0]};
        /* cone surface normal tilts by the taper slope along the axis */
        float dr = (r1 - r0) / L;
        for (uint32_t k = 0; k < nsides; k++) {
            float a0 = k2pi * (float)k / (float)nsides;
            float a1 = k2pi * (float)(k + 1) / (float)nsides;
            float ca[2] = {cosf(a0), cosf(a1)}, sa[2] = {sinf(a0), sinf(a1)};
            /* ring verts at both ends + radial/normal per corner */
            float V[4][3], N[4][3];
            for (int corner = 0; corner < 4; corner++) {
                int side = (corner >= 2);                     /* 0:end0  1:end1 */
                int e = (corner == 0 || corner == 3) ? 0 : 1; /* angle index */
                const float *bp = side ? p1 : p0;
                float rr = side ? r1 : r0;
                float rad[3] = {ca[e] * e1[0] + sa[e] * e2[0],
                                ca[e] * e1[1] + sa[e] * e2[1],
                                ca[e] * e1[2] + sa[e] * e2[2]};
                for (int a = 0; a < 3; a++) V[corner][a] = bp[a] + rr * rad[a];
                float nn[3] = {rad[0] - dr * ah[0], rad[1] - dr * ah[1],
                               rad[2] - dr * ah[2]};
                float nl = sqrtf(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]);
                if (nl < 1e-20f) nl = 1.0f;
                for (int a = 0; a < 3; a++) N[corner][a] = nn[a] / nl;
            }
            /* quad (end0_k, end0_k+1, end1_k+1, end1_k) -> 2 tris, CCW outward */
            static const int idx[2][3] = {{0, 1, 2}, {0, 2, 3}};
            for (int t = 0; t < 2; t++) {
                if (total >= first && written < cap) {
                    for (int c = 0; c < 3; c++) {
                        int w = idx[t][c];
                        size_t vert = written * 3 + (size_t)c;
                        if (pos) {
                            pos[vert * 3 + 0] = V[w][0];
                            pos[vert * 3 + 1] = V[w][1];
                            pos[vert * 3 + 2] = V[w][2];
                        }
                        if (nrm) {
                            nrm[vert * 3 + 0] = N[w][0];
                            nrm[vert * 3 + 1] = N[w][1];
                            nrm[vert * 3 + 2] = N[w][2];
                        }
                    }
                    written++;
                }
                total++;
            }
        }
    }
    if (total_out) *total_out = total;
    if (written_out) *written_out = written;
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_curve_tessellate(const lrt_tri_scene *s, uint32_t nsides,
                                    float *pos, float *nrm, size_t cap,
                                    size_t *ntris_out) {
    size_t total = 0;
    lrt_result result = lrt_tri_curve_tessellate_range_impl(
        s, nsides, 0, pos, nrm, cap, &total, NULL);
    if (ntris_out) *ntris_out = total;
    return result;
}

lrt_result lrt_tri_curve_tessellate_range(const lrt_tri_scene *s,
                                          uint32_t nsides, size_t first,
                                          float *pos, float *nrm, size_t cap,
                                          size_t *ntris_out) {
    size_t written = 0;
    lrt_result result = lrt_tri_curve_tessellate_range_impl(
        s, nsides, first, pos, nrm, cap, NULL, &written);
    if (ntris_out) *ntris_out = written;
    return result;
}

lrt_tri_scene *lrt_sdfprim_scene_build(const uint32_t *types,
                                       const float *centers, const float *params,
                                       size_t nprims,
                                       const lrt_tri_build_options *opts,
                                       lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!types || !centers || !params || nprims == 0 || nprims > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts)
        o = *opts;
    else
        memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    float *brad = (float *)malloc(nprims * sizeof(float));
    if (!brad) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.sdf_types = types;
    bc.sdf_centers = centers;
    bc.sdf_params = params;
    bc.sdf_brad = brad;
    bc.emit_kind = TRI_PRIM_SDF;
    bc.block_stride = (uint32_t)sizeof(lrt_sdf4);
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        free(brad);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *c = &centers[i * 3];
        const float *p = &params[i * 3];
        for (int k = 0; k < 3; k++)
            if (!isfinite(c[k]) || !isfinite(p[k])) bad = 1;
        float ext[3], br;
        switch (types[i]) {
        case TRI_SDF_BOX:
            ext[0] = fabsf(p[0]); ext[1] = fabsf(p[1]); ext[2] = fabsf(p[2]);
            br = sqrtf(ext[0] * ext[0] + ext[1] * ext[1] + ext[2] * ext[2]);
            break;
        case TRI_SDF_TORUS: {
            float Rr = tri_box_add(fabsf(p[0]), fabsf(p[1])); /* outward under LEAF_BOX_EXACT */
            ext[0] = Rr; ext[1] = fabsf(p[1]); ext[2] = Rr;
            br = Rr;
            break;
        }
        default: /* sphere */
            ext[0] = ext[1] = ext[2] = fabsf(p[0]);
            br = fabsf(p[0]);
            break;
        }
#ifdef LRT_TRI_LEAF_BOX_EXACT
        /* br clips the ray interval before sphere tracing; the box case's
         * sqrt of a rounded sum may round inward, so widen by 4u (+tiny). */
        br += br * 0x1p-22f + 1e-30f;
#endif
        brad[i] = br;
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = tri_box_sub(c[a], ext[a]);
            bc.phi[i * 3 + a] = tri_box_add(c[a], ext[a]);
            bc.cen[i * 3 + a] = c[a];
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        free(brad);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, TRI_PRIM_SDF, num_threads, err);
    tri_free_aabb_scratch(&bc);
    free(brad);
    return s;
}

lrt_tri_scene *lrt_points_scene_build(const float *centers, const float *radii,
                                      const float *normals, int point_type,
                                      size_t nprims,
                                      const lrt_tri_build_options *opts,
                                      lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!centers || !radii || nprims == 0 || nprims > 0x07FFFFFFu ||
        point_type < TRI_POINT_SPHERE || point_type > TRI_POINT_ELLIPSE ||
        ((point_type == TRI_POINT_ORIENTED_DISC ||
          point_type == TRI_POINT_ELLIPSE) && !normals)) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.points_xyz = centers;
    bc.points_r = radii;
    bc.points_n = normals;
    bc.emit_kind = TRI_PRIM_POINT;
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }

    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *c = &centers[i * 3];
        float r = radii[i];
        if (!isfinite(c[0]) || !isfinite(c[1]) || !isfinite(c[2]) ||
            !isfinite(r))
            bad = 1;
        float rr = r > 0.0f ? r : 0.0f;
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = tri_box_sub(c[a], rr);
            bc.phi[i * 3 + a] = tri_box_add(c[a], rr);
            bc.cen[i * 3 + a] = c[a];
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }

    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, TRI_PRIM_POINT, num_threads, err);
    if (s) {
        s->point_type = point_type;
#if LRT_TRI_HAS_SSE4
        s->kernel_name = "point-bvh4/" LRT_SIMD4_SUFFIX;
#else
        s->kernel_name = "point-bvh4/scalar";
#endif
    }
    tri_free_aabb_scratch(&bc);
    return s;
}

static lrt_tri_scene *lrt_ellipse_scene_build_impl(
    const float *centers, const float *radii_xy, const float *normals,
    const float *major_axes, size_t nprims,
    const lrt_tri_build_options *opts, lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!centers || !radii_xy || !normals || nprims == 0 ||
        nprims > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) o = *opts;
    else memset(&o, 0, sizeof(o));
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = nprims;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.points_xyz = centers;
    bc.points_n = normals;
    bc.emit_kind = TRI_PRIM_POINT;
    if (tri_alloc_aabb_scratch(&bc, nprims)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    float *major = (float *)malloc(nprims * sizeof(float));
    float *minor = (float *)malloc(nprims * sizeof(float));
    float *angles = (float *)calloc(nprims, sizeof(float));
    if (!major || !minor || !angles) {
        free(major); free(minor); free(angles); tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    int bad = 0;
    for (size_t i = 0; i < nprims; i++) {
        const float *c = &centers[i * 3];
        const float rx = radii_xy[i * 2 + 0], ry = radii_xy[i * 2 + 1];
        major[i] = rx; minor[i] = ry;
        if (!isfinite(c[0]) || !isfinite(c[1]) || !isfinite(c[2]) ||
            !isfinite(rx) || !isfinite(ry) || rx <= 0.0f || ry <= 0.0f)
            bad = 1;
        const float r = fmaxf(rx, ry);
        for (int a = 0; a < 3; a++) {
            bc.plo[i * 3 + a] = tri_box_sub(c[a], r);
            bc.phi[i * 3 + a] = tri_box_add(c[a], r);
            bc.cen[i * 3 + a] = c[a];
        }
        if (major_axes) {
            float nx = normals[i * 3 + 0], ny = normals[i * 3 + 1],
                  nz = normals[i * 3 + 2];
            float nl = sqrtf(nx * nx + ny * ny + nz * nz);
            if (nl > 1.0e-20f) {
                nx /= nl; ny /= nl; nz /= nl;
                float ax = fabsf(ny) < 0.9f ? 0.0f : 1.0f;
                float ay = fabsf(ny) < 0.9f ? 1.0f : 0.0f;
                float ux = ay * nz, uy = -ax * nz, uz = ax * ny - ay * nx;
                float ul = sqrtf(ux * ux + uy * uy + uz * uz);
                if (ul > 1.0e-20f) {
                    ux /= ul; uy /= ul; uz /= ul;
                    float vx = ny * uz - nz * uy, vy = nz * ux - nx * uz,
                          vz = nx * uy - ny * ux;
                    const float *m = &major_axes[i * 3];
                    float dotn = m[0] * nx + m[1] * ny + m[2] * nz;
                    float mx = m[0] - dotn * nx, my = m[1] - dotn * ny,
                          mz = m[2] - dotn * nz;
                    float ml = sqrtf(mx * mx + my * my + mz * mz);
                    if (ml > 1.0e-20f)
                        angles[i] = atan2f(mx * vx + my * vy + mz * vz,
                                           mx * ux + my * uy + mz * uz);
                }
            }
        }
        bc.indices[i] = (uint32_t)i;
    }
    if (bad) {
        free(major); free(minor); tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    bc.points_r = major;
    bc.points_ry = minor;
    bc.points_angle = angles;
    lrt_tri_scene *s =
        tri_finish_aabb_build(&bc, nprims, TRI_PRIM_POINT, num_threads, err);
    if (s) {
        s->point_type = TRI_POINT_ELLIPSE;
        s->kernel_name = "point-ellipse-bvh4/scalar";
    }
    free(major); free(minor); free(angles); tri_free_aabb_scratch(&bc);
    return s;
}

lrt_tri_scene *lrt_ellipse_scene_build(const float *centers,
                                       const float *radii_xy,
                                       const float *normals, size_t nprims,
                                       const lrt_tri_build_options *opts,
                                       lrt_result *err) {
    return lrt_ellipse_scene_build_impl(centers, radii_xy, normals, NULL,
                                         nprims, opts, err);
}

lrt_tri_scene *lrt_ellipse_scene_build_oriented(
    const float *centers, const float *radii_xy, const float *normals,
    const float *major_axes, size_t nprims, const lrt_tri_build_options *opts,
    lrt_result *err) {
    if (!major_axes) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    return lrt_ellipse_scene_build_impl(centers, radii_xy, normals, major_axes,
                                         nprims, opts, err);
}

/* --------------------------------------------------------------------------
 * Quantized triangle scenes (approximate / LOD / preview).
 * ------------------------------------------------------------------------ */

/* AABB of a quantized leaf, decoded (used to set node bounds that enclose the
 * decoded - and, conservative-mode, dilated - geometry). */
static void tri_qtri_leaf_box(const lrt_tri_scene *s, uint32_t ref, float lo[3],
                              float hi[3]) {
    lo[0] = lo[1] = lo[2] = TRI_INF_F;
    hi[0] = hi[1] = hi[2] = -TRI_INF_F;
    uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
    for (uint32_t b = 0; b < nblk; b++) {
        const void *blk = tri_block_ptr(s->blocks, blk0 + b, s->block_stride);
        for (int lane = 0; lane < 4; lane++) {
            if (tri_qtri_prim(s, blk, lane) == LRT_TRI_NO_HIT) continue;
            float v0[3], v1[3], v2[3];
            tri_qtri_decode_lane(s, blk, lane, v0, v1, v2);
#ifdef LRT_TRI_LEAF_BOX_EXACT
            /* The intersector tests v0 + u*fl(v1-v0) + v*fl(v2-v0) (see
             * tri_qtri_*_scalar), whose corners are not v1, v2: bracket them
             * exactly, as tri_leaf_prim_aabb does for plain triangles. */
            for (int a = 0; a < 3; a++) {
                float bl, bh, cl, ch;
                tri_sum_bracket(v0[a], v1[a] - v0[a], &bl, &bh);
                tri_sum_bracket(v0[a], v2[a] - v0[a], &cl, &ch);
                float mn = v0[a] < bl ? v0[a] : bl;
                mn = mn < cl ? mn : cl;
                float mx = v0[a] > bh ? v0[a] : bh;
                mx = mx > ch ? mx : ch;
#else
            for (int a = 0; a < 3; a++) {
                float mn = v0[a] < v1[a] ? v0[a] : v1[a];
                mn = mn < v2[a] ? mn : v2[a];
                float mx = v0[a] > v1[a] ? v0[a] : v1[a];
                mx = mx > v2[a] ? mx : v2[a];
#endif
                if (mn < lo[a]) lo[a] = mn;
                if (mx > hi[a]) hi[a] = mx;
            }
        }
    }
}

/* Recompute every BVH4 node's child bounds from the DECODED leaf geometry
 * (mandatory: quantized/dilated verts drift outside the true AABB, so the build
 * bounds could cull the leaf holding the closest hit). Reverse-index bottom-up
 * (children have higher node indices). Returns 1 on OOM. */
static int tri_qtri_recompute_node_bounds(lrt_tri_scene *s) {
    if (s->node_count == 0) {
        tri_qtri_leaf_box(s, s->root, s->root_lo, s->root_hi);
        return 0;
    }
    float *nlo = (float *)malloc((size_t)s->node_count * 3 * sizeof(float));
    float *nhi = (float *)malloc((size_t)s->node_count * 3 * sizeof(float));
    if (!nlo || !nhi) {
        free(nlo);
        free(nhi);
        return 1;
    }
    for (uint32_t i = s->node_count; i-- > 0;) {
        lrt_bvh4_node *w = &s->nodes4[i];
        float blo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
        float bhi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
        for (uint32_t c = 0; c < w->nchildren; c++) {
            float clo[3], chi[3];
            if (TRI_REF_IS_LEAF(w->child[c])) {
                tri_qtri_leaf_box(s, w->child[c], clo, chi);
            } else {
                uint32_t M = TRI_REF_NODE(w->child[c]);
                for (int a = 0; a < 3; a++) {
                    clo[a] = nlo[(size_t)M * 3 + a];
                    chi[a] = nhi[(size_t)M * 3 + a];
                }
            }
            w->lo_x[c] = clo[0]; w->lo_y[c] = clo[1]; w->lo_z[c] = clo[2];
            w->hi_x[c] = chi[0]; w->hi_y[c] = chi[1]; w->hi_z[c] = chi[2];
            for (int a = 0; a < 3; a++) {
                if (clo[a] < blo[a]) blo[a] = clo[a];
                if (chi[a] > bhi[a]) bhi[a] = chi[a];
            }
        }
        for (int a = 0; a < 3; a++) {
            nlo[(size_t)i * 3 + a] = blo[a];
            nhi[(size_t)i * 3 + a] = bhi[a];
        }
    }
    if (TRI_REF_IS_LEAF(s->root)) {
        tri_qtri_leaf_box(s, s->root, s->root_lo, s->root_hi);
    } else {
        uint32_t rn = TRI_REF_NODE(s->root);
        for (int a = 0; a < 3; a++) {
            s->root_lo[a] = nlo[(size_t)rn * 3 + a];
            s->root_hi[a] = nhi[(size_t)rn * 3 + a];
        }
    }
    free(nlo);
    free(nhi);
    return 0;
}

lrt_tri_scene *lrt_qtri_scene_build(const float *vertices, size_t ntris,
                                    lrt_qtri_format fmt, unsigned flags,
                                    const lrt_tri_build_options *opts,
                                    lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!vertices || ntris == 0 || ntris > 0x07FFFFFFu || fmt < 0 ||
        fmt > LRT_QTRI_FP4) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_build_options o;
    if (opts) {
        o = *opts;
    } else {
        memset(&o, 0, sizeof(o));
    }
    unsigned num_threads = o.num_threads ? o.num_threads : 1u;
    uint32_t max_leaf = o.max_leaf_size ? o.max_leaf_size : TRI_DEFAULT_LEAF;
    if (max_leaf > TRI_MAX_LEAF) max_leaf = TRI_MAX_LEAF;

    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.verts = vertices;
    bc.ntris = ntris;
    bc.max_leaf = max_leaf;
    bc.block_shift = 2u; /* BVH4 */
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    bc.emit_kind = TRI_PRIM_QTRI;
    if (tri_alloc_aabb_scratch(&bc, ntris)) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    if (tri_precompute(&bc, num_threads)) {
        tri_free_aabb_scratch(&bc);
        tri_set_err(err, LRT_RESULT_INVALID_BOUNDS);
        return NULL;
    }
    uint32_t b_root = tri_build_binary(&bc, num_threads);

    lrt_tri_scene *s = NULL;
    if (!bc.failed) {
        s = (lrt_tri_scene *)calloc(1, sizeof(lrt_tri_scene));
        if (!s) bc.failed = 1;
    }
    if (!bc.failed) {
        s->layout = 4;
        s->prim_kind = TRI_PRIM_QTRI;
        s->qfmt = (int)fmt;
        s->qflags = flags;
        s->block_stride = lrt_qtri_block_stride((int)fmt);
        if (fmt == LRT_QTRI_Q16) {
            const tri_bnode *rt = &bc.bnodes[b_root];
            float mf = (flags & LRT_QTRI_CONSERVATIVE) ? tri_qtri_mfrac(fmt)
                                                       : 0.0f;
            for (int a = 0; a < 3; a++) {
                float ext = rt->hi[a] - rt->lo[a];
                float m = mf * (ext > 1e-20f ? ext : 1.0f);
                float glo = rt->lo[a] - m, gext = ext + 2.0f * m;
                s->qgrid_org[a] = glo;
                s->qgrid_scale[a] =
                    gext > 0.0f ? (gext / 65535.0f) * (1.0f + 4e-7f) : 0.0f;
            }
        }
        uint32_t node_cap, block_cap;
        tri_collapse_caps(&bc, 4, b_root, &node_cap, &block_cap);
        s->nodes4 = (lrt_bvh4_node *)tri_aligned_alloc(
            64, (size_t)node_cap * sizeof(lrt_bvh4_node));
        s->blocks = tri_aligned_alloc(64, (size_t)block_cap * s->block_stride);
        if (!s->nodes4 || !s->blocks) {
            bc.failed = 1;
        } else if (tri_collapse_into(s, &bc, b_root, node_cap, block_cap)) {
            bc.failed = 1;
        } else if (tri_qtri_recompute_node_bounds(s)) {
            bc.failed = 1;
        }
    }
    tri_free_aabb_scratch(&bc);
    if (bc.failed) {
        lrt_tri_scene_free(s);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    static const char *names[4] = {"qtri-q16-bvh4", "qtri-q8-bvh4",
                                   "qtri-fp8-bvh4", "qtri-fp4-bvh4"};
    s->kernel_name = names[fmt];
    return s;
}

/* --------------------------------------------------------------------------
 * Sphere tracing for implicit surfaces (signed distance fields).
 * ------------------------------------------------------------------------ */

int lrt_sdf_sphere_trace(const float org[3], const float dir[3], float tmin,
                         float tmax, lrt_sdf_cb sdf, void *user,
                         const lrt_sdf_params *params, lrt_sdf_hit *out) {
    if (out) {
        out->hit = 0;
        out->iters = 0;
    }
    if (!sdf || !org || !dir) return 0;
    lrt_sdf_params p;
    if (params) {
        p = *params;
    } else {
        memset(&p, 0, sizeof(p));
    }
    unsigned max_steps = p.max_steps ? p.max_steps : 128u;
    float eps = p.epsilon > 0.0f ? p.epsilon : 1e-4f;
    float omega = p.over_relax;
    if (!(omega >= 1.0f && omega < 2.0f)) omega = 1.0f;

    /* March along the normalized direction in Euclidean units; convert the
     * interval and the reported t to/from |dir| units so the result matches
     * the rest of the library. */
    float len = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (!(len > 0.0f) || !isfinite(len)) return 0;
    float inv_len = 1.0f / len;
    float d[3] = {dir[0] * inv_len, dir[1] * inv_len, dir[2] * inv_len};
    float t0 = tmin * len, t1 = tmax * len;
    if (!(t1 > t0)) return 0;

    float t = t0;
    float ps[3] = {org[0] + t * d[0], org[1] + t * d[1], org[2] + t * d[2]};
    float sign = sdf(ps, user) < 0.0f ? -1.0f : 1.0f; /* support origin inside */
    float prev_radius = 0.0f, step = 0.0f;
    unsigned i = 0;
    int got = 0;
    for (; i < max_steps; i++) {
        float pp[3] = {org[0] + t * d[0], org[1] + t * d[1], org[2] + t * d[2]};
        float signed_radius = sign * sdf(pp, user);
        float radius = fabsf(signed_radius);
        int sor_fail = omega > 1.0f && (radius + prev_radius) < step;
        if (sor_fail) {
            step -= omega * step; /* undo the overshoot, fall back to classic */
            omega = 1.0f;
        } else {
            step = signed_radius * omega;
        }
        prev_radius = radius;
        float eps_t = p.t_eps_scale > 0.0f ? eps * (1.0f + p.t_eps_scale * t)
                                           : eps;
        if (!sor_fail && radius < eps_t) {
            got = 1;
            break;
        }
        t += step;
        if (t > t1) break; /* exited the interval: miss */
        if (t < t0) t = t0;
    }
    if (!got) return 0;
    if (out) {
        out->t = t * inv_len;
        out->p[0] = org[0] + t * d[0];
        out->p[1] = org[1] + t * d[1];
        out->p[2] = org[2] + t * d[2];
        out->iters = i;
        out->hit = 1;
        out->n[0] = out->n[1] = out->n[2] = 0.0f;
        if (p.normal_eps > 0.0f) {
            float h = p.normal_eps;
            float ex = out->p[0], ey = out->p[1], ez = out->p[2];
            float nx = 0.0f, ny = 0.0f, nz = 0.0f, s;
            /* tetrahedron finite differences (4 evals): n ~ grad(sdf) */
            float q0[3] = {ex + h, ey - h, ez - h};
            s = sdf(q0, user);
            nx += s;
            ny -= s;
            nz -= s;
            float q1[3] = {ex - h, ey - h, ez + h};
            s = sdf(q1, user);
            nx -= s;
            ny -= s;
            nz += s;
            float q2[3] = {ex - h, ey + h, ez - h};
            s = sdf(q2, user);
            nx -= s;
            ny += s;
            nz -= s;
            float q3[3] = {ex + h, ey + h, ez + h};
            s = sdf(q3, user);
            nx += s;
            ny += s;
            nz += s;
            float nl = sqrtf(nx * nx + ny * ny + nz * nz);
            if (nl > 0.0f) {
                out->n[0] = nx / nl;
                out->n[1] = ny / nl;
                out->n[2] = nz / nl;
            }
        }
    }
    return 1;
}

/* BVH-accelerated SDF scene: each blob is a user primitive whose intersector
 * clips the ray to the blob AABB and sphere-traces within that interval. */
typedef struct sdf_table {
    size_t nblobs;
    lrt_sdf_params params;
    lrt_sdf_blob blobs[]; /* flexible array; one allocation, freed by owned_user */
} sdf_table;

/* Clip the ray to an AABB, returning the [t_enter, t_exit] sub-interval (in
 * |dir| units) intersected with [tmin, tmax]. Returns 0 if it misses. */
static int sdf_clip_aabb(const lrt_ray *ray, const float aabb[6],
                         float *t_enter, float *t_exit) {
    float te = ray->tmin, tx = ray->tmax;
    for (int a = 0; a < 3; a++) {
        float dd = ray->dir[a];
        float inv = dd != 0.0f ? 1.0f / dd : (dd < 0.0f ? -1e30f : 1e30f);
        float ta = (aabb[a] - ray->org[a]) * inv;
        float tb = (aabb[3 + a] - ray->org[a]) * inv;
        if (ta > tb) {
            float tmp = ta;
            ta = tb;
            tb = tmp;
        }
        if (ta > te) te = ta;
        if (tb < tx) tx = tb;
    }
    if (te > tx) return 0;
    *t_enter = te;
    *t_exit = tx;
    return 1;
}

static int sdf_blob_isect(const lrt_ray *ray, uint32_t prim, void *user,
                          float *t, float *u, float *v) {
    const sdf_table *T = (const sdf_table *)user;
    const lrt_sdf_blob *blob = &T->blobs[prim];
    float te, tx;
    if (!sdf_clip_aabb(ray, blob->aabb, &te, &tx)) return 0;
    lrt_sdf_hit hit;
    if (lrt_sdf_sphere_trace(ray->org, ray->dir, te, tx, blob->sdf, blob->user,
                             &T->params, &hit) &&
        hit.t >= ray->tmin && hit.t < ray->tmax) {
        *t = hit.t;
        *u = 0.0f;
        *v = 0.0f;
        return 1;
    }
    return 0;
}

lrt_tri_scene *lrt_sdf_scene_build(const lrt_sdf_blob *blobs, size_t nblobs,
                                   const lrt_sdf_params *params,
                                   const lrt_tri_build_options *opts,
                                   lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!blobs || nblobs == 0 || nblobs > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    sdf_table *T =
        (sdf_table *)malloc(sizeof(sdf_table) + nblobs * sizeof(lrt_sdf_blob));
    float *aabbs = (float *)malloc(nblobs * 6 * sizeof(float));
    if (!T || !aabbs) {
        free(T);
        free(aabbs);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    T->nblobs = nblobs;
    if (params) {
        T->params = *params;
    } else {
        memset(&T->params, 0, sizeof(T->params));
    }
    int bad = 0;
    for (size_t i = 0; i < nblobs; i++) {
        if (!blobs[i].sdf) bad = 1;
        T->blobs[i] = blobs[i];
        for (int k = 0; k < 6; k++) aabbs[i * 6 + k] = blobs[i].aabb[k];
    }
    if (bad) {
        free(T);
        free(aabbs);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }

    lrt_tri_scene *s =
        lrt_user_scene_build(aabbs, nblobs, sdf_blob_isect, NULL, T, opts, err);
    free(aabbs);
    if (!s) {
        free(T);
        return NULL;
    }
    s->owned_user = T; /* freed by lrt_tri_scene_free */
    return s;
}

/* --------------------------------------------------------------------------
 * Serialization: save/load a built triangle or curve scene; zero-copy mmap.
 * Nodes and blocks are POD with internal indices, so they serialize as raw
 * bytes. User/sphere/SDF scenes hold callbacks and cannot be serialized.
 * ------------------------------------------------------------------------ */
#define LRT_TRI_FILE_VERSION 2u
#define LRT_TRI_FILE_ALIGN 64u

typedef struct lrt_tri_file_header {
    char magic[4]; /* 'L','R','T','S' */
    uint32_t version;
    uint32_t endian; /* 0x01020304 */
    uint32_t flags;  /* bit0 curve, bit1 quantized */
    uint32_t layout; /* 4 or 8 */
    uint32_t prim_kind;
    uint32_t node_count;
    uint32_t block_count;
    uint32_t root;
    uint32_t node_stride;
    uint32_t block_stride;
    uint32_t reserved0;
    float root_lo[3];
    float root_hi[3];
    uint64_t node_offset;
    uint64_t block_offset;
    uint64_t file_size;
    /* v2: optional aux region (after blocks) for side data not in nodes/blocks
     * (trimmed-NURBS trim loops). aux_size == 0 => none (and v1 files read 0 here
     * from their zero padding, so they load unchanged). */
    uint64_t aux_offset;
    uint64_t aux_size;
} lrt_tri_file_header;
_Static_assert(sizeof(lrt_tri_file_header) == 112, "file header must be 112 bytes");

/* On-disk aux sub-header (trimmed-NURBS trim loops), at h.aux_offset. */
typedef struct lrt_tri_aux_header {
    uint32_t nloops;
    uint32_t npts; /* total (u,v) points */
    /* followed by: uint32 loop_off[nloops+1]; float pts[2*npts]; */
} lrt_tri_aux_header;

static size_t tri_align_up(size_t x, size_t a) {
    return (x + a - 1u) & ~(a - 1u);
}

static size_t tri_node_stride(int layout, int quantized) {
    return layout == 4    ? sizeof(lrt_bvh4_node)
           : layout == 16 ? sizeof(lrt_bvh16_node)
           : quantized    ? sizeof(lrt_bvh8q_node)
                          : sizeof(lrt_bvh8_node);
}

/* Direct access to a scene's resident node/block buffers + metadata, for GPU
 * backends that upload in-memory scenes without the LRTS blob round-trip (e.g.
 * trimmed NURBS, whose trim side data is not in the v1 blob). Returns 0 on
 * success; mmapped/quantized-node scenes are still returned (caller checks). */
int lrt_tri_curve_shared_data(const lrt_tri_scene *s, const float **points,
                              const uint32_t **start_bits, const uint32_t **ranks,
                              uint32_t *npoints) {
    if (!s || !s->line_pts) return -1;
    if (points) *points = s->line_pts;
    if (start_bits) *start_bits = s->line_start;
    if (ranks) *ranks = s->line_rank;
    if (npoints) *npoints = s->line_npts;
    return 0;
}

int lrt_tri_scene_raw(const lrt_tri_scene *s, const void **nodes,
                      uint32_t *node_count, uint32_t *node_stride,
                      const void **blocks, uint32_t *block_count,
                      uint32_t *block_stride, uint32_t *root, uint32_t *layout,
                      uint32_t *prim_kind, uint32_t *point_type) {
    if (!s) return -1;
    const void *np = s->layout == 4 ? (const void *)s->nodes4
                     : s->quantized ? (const void *)s->nodes8q
                                    : (const void *)s->nodes8;
    if (nodes) *nodes = np;
    if (node_count) *node_count = s->node_count;
    if (node_stride) *node_stride = (uint32_t)tri_node_stride(s->layout, s->quantized);
    if (blocks) *blocks = s->blocks;
    if (block_count) *block_count = s->block_count;
    if (block_stride) *block_stride = s->block_stride;
    if (root) *root = s->root;
    if (layout) *layout = (uint32_t)s->layout;
    if (prim_kind) *prim_kind = (uint32_t)s->prim_kind;
    if (point_type) *point_type = (uint32_t)s->point_type;
    return 0;
}

/* Trim loops of a trimmed-NURBS scene (NULL/0 for other kinds). loop_off has
 * nloops+1 prefix offsets into pts; npts = total (u,v) points. */
int lrt_tri_scene_trim_data(const lrt_tri_scene *s, uint32_t *nloops,
                            const uint32_t **loop_off, const float **pts,
                            uint32_t *npts) {
    if (!s) return -1;
    if (nloops) *nloops = s->trim_nloops;
    if (loop_off) *loop_off = s->trim_loop_off;
    if (pts) *pts = s->trim_pts;
    if (npts)
        *npts = (s->trim_nloops && s->trim_loop_off)
                    ? s->trim_loop_off[s->trim_nloops]
                    : 0u;
    return 0;
}

int lrt_tri_surface_shade_data(const lrt_tri_scene *s, const float **cps,
                               const float **dom, uint32_t *nprims,
                               uint32_t *stride) {
    if (!s || !s->shade_cps) return -1;
    if (cps) *cps = s->shade_cps;
    if (dom) *dom = s->shade_dom;
    if (nprims) *nprims = s->shade_nprims;
    if (stride) *stride = s->shade_stride;
    return 0;
}

static int tri_ref_in_range(uint32_t ref, uint32_t node_count,
                            uint32_t block_count) {
    if (TRI_REF_IS_LEAF(ref)) {
        uint64_t blk = TRI_REF_BLOCK(ref);
        uint64_t nb = TRI_REF_NBLOCKS(ref);
        return blk + nb <= (uint64_t)block_count;
    }
    return TRI_REF_NODE(ref) < node_count;
}

/* Walk every node's child refs (and root) checking they stay in bounds, so a
 * corrupt file cannot drive the hot traversal out of bounds. */
static int tri_validate_refs(const lrt_tri_scene *s) {
    /* node_count == 0 is valid: a tiny scene whose root is a single leaf ref. */
    if (!tri_ref_in_range(s->root, s->node_count, s->block_count)) return 0;
    unsigned maxc = s->layout == 4 ? 4u : 8u;
    for (uint32_t i = 0; i < s->node_count; i++) {
        const uint32_t *child;
        uint32_t nch;
        if (s->layout == 4) {
            child = s->nodes4[i].child;
            nch = s->nodes4[i].nchildren;
        } else if (s->quantized) {
            child = s->nodes8q[i].child;
            nch = s->nodes8q[i].nchildren;
        } else {
            child = s->nodes8[i].child;
            nch = s->nodes8[i].nchildren;
        }
        if (nch > maxc) return 0;
        for (uint32_t c = 0; c < nch; c++)
            if (!tri_ref_in_range(child[c], s->node_count, s->block_count))
                return 0;
    }
    return 1;
}

static const void *tri_scene_nodes_ptr(const lrt_tri_scene *s) {
    return s->layout == 4    ? (const void *)s->nodes4
           : s->quantized    ? (const void *)s->nodes8q
                             : (const void *)s->nodes8;
}

static void tri_set_kernel_name(lrt_tri_scene *s) {
    if (s->prim_kind == TRI_PRIM_CURVE) {
#if LRT_TRI_HAS_SSE4
        s->kernel_name = "curve-bvh4/" LRT_SIMD4_SUFFIX;
#else
        s->kernel_name = "curve-bvh4/scalar";
#endif
        return;
    }
#if LRT_TRI_HAS_AVX2
    s->kernel_name = s->layout == 4 ? "bvh4/sse4"
                     : s->quantized ? "bvh8q/avx2"
                                    : "bvh8/avx2";
#elif LRT_TRI_NEON_SHIM
    s->kernel_name = s->layout == 4 ? "bvh4/neon"
                     : s->layout == 16 ? "bvh16/sve"
                     : s->quantized ? (LRT_TRI_HAS_SVE ? "bvh8q/sve" : "bvh8q/scalar")
                                    : (LRT_TRI_HAS_SVE ? "bvh8/sve" : "bvh8/scalar");
#elif LRT_TRI_HAS_SSE4
    s->kernel_name = s->layout == 4 ? "bvh4/sse4"
                     : s->quantized ? "bvh8q/scalar"
                                    : "bvh8/scalar";
#else
    s->kernel_name = s->layout == 4 ? "bvh4/scalar"
                     : s->quantized ? "bvh8q/scalar"
                                    : "bvh8/scalar";
#endif
}

static void tri_recompute_stats(lrt_tri_scene *s) {
    s->stats.node_count = s->node_count;
    s->stats.leaf_count = 0; /* not retained across serialization */
    s->stats.max_depth = 0;
    s->stats.memory_bytes =
        (size_t)s->node_count * tri_node_stride(s->layout, s->quantized) +
        (size_t)s->block_count * s->block_stride;
    s->stats.sah_cost = 0.0f;
}

/* Expected leaf-block stride for a serializable prim_kind (0 = not
 * serializable: USER scenes use host callbacks; QTRI needs an out-of-header
 * grid). */
static uint32_t tri_kind_block_stride(int prim_kind, int layout) {
    switch (prim_kind) {
    case TRI_PRIM_TRI: return (uint32_t)tri_block_size(layout);
    case TRI_PRIM_CURVE: return (uint32_t)sizeof(lrt_crv4);
    case TRI_PRIM_SPHERE:
    case TRI_PRIM_POINT: return (uint32_t)tri_block_size(4);
    case TRI_PRIM_QUAD:
    case TRI_PRIM_TETRA:
    case TRI_PRIM_BILINEAR: return (uint32_t)sizeof(lrt_quad4);
    case TRI_PRIM_BEZPATCH: return (uint32_t)sizeof(lrt_bezpatch4);
    case TRI_PRIM_RBEZPATCH:
    case TRI_PRIM_TRIMNURBS: return (uint32_t)sizeof(lrt_rbezpatch4);
    case TRI_PRIM_SDF: return (uint32_t)sizeof(lrt_sdf4);
    case TRI_PRIM_RLCURVE: return (uint32_t)sizeof(lrt_rlc4);
    case TRI_PRIM_FLATCURVE: return (uint32_t)sizeof(lrt_flat4);
    case TRI_PRIM_BEZCURVE: return (uint32_t)sizeof(lrt_bez4);
    case TRI_PRIM_RIBBON: return (uint32_t)sizeof(lrt_ribbon4);
    case TRI_PRIM_RFRIBBON: return (uint32_t)sizeof(lrt_rfribbon4);
    case TRI_PRIM_RIBBON3: return (uint32_t)sizeof(lrt_ribbon3_4);
    default: return 0u;
    }
}

lrt_result lrt_tri_scene_save_to_memory(const lrt_tri_scene *s, void **buf,
                                        size_t *n) {
    if (!s || !buf || !n) return LRT_RESULT_INVALID_ARGUMENT;
    *buf = NULL;
    *n = 0;
    if (tri_kind_block_stride(s->prim_kind, s->layout) == 0)
        return LRT_RESULT_INVALID_ARGUMENT; /* callbacks/qtri can't serialize */
    if (s->qnode != 0)
        return LRT_RESULT_INVALID_ARGUMENT; /* qnode format not in the v1 header */
    if (s->layout == 16)
        return LRT_RESULT_INVALID_ARGUMENT; /* BVH16 not in the serialization format */
    size_t nstride = tri_node_stride(s->layout, s->quantized);
    size_t bstride = s->block_stride;
    size_t node_off =
        tri_align_up(sizeof(lrt_tri_file_header), LRT_TRI_FILE_ALIGN);
    size_t nodes_bytes = (size_t)s->node_count * nstride;
    size_t block_off = tri_align_up(node_off + nodes_bytes, LRT_TRI_FILE_ALIGN);
    size_t blocks_bytes = (size_t)s->block_count * bstride;
    /* v2 aux region (trimmed-NURBS trim loops), after the blocks. */
    size_t aux_off = 0, aux_bytes = 0, aux_npts = 0;
    if (s->prim_kind == TRI_PRIM_TRIMNURBS && s->trim_nloops > 0) {
        aux_npts = s->trim_loop_off ? s->trim_loop_off[s->trim_nloops] : 0;
        aux_bytes = sizeof(lrt_tri_aux_header) +
                    (size_t)(s->trim_nloops + 1) * sizeof(uint32_t) +
                    aux_npts * 2 * sizeof(float);
        aux_off = tri_align_up(block_off + blocks_bytes, LRT_TRI_FILE_ALIGN);
    }
#ifdef LRT_TRI_WATERTIGHT_TRI
    /* Watertight-leaf exact vertices ride in the aux region too: header
     * {nloops = 0, npts = ntris}, then float[9 * ntris]. */
    if (s->prim_kind == TRI_PRIM_TRI && s->wblk && s->original_ntris > 0) {
        aux_npts = s->original_ntris;
        aux_bytes = sizeof(lrt_tri_aux_header) + aux_npts * 9 * sizeof(float);
        aux_off = tri_align_up(block_off + blocks_bytes, LRT_TRI_FILE_ALIGN);
    }
#endif
    size_t total = aux_bytes ? aux_off + aux_bytes : block_off + blocks_bytes;
    unsigned char *out = (unsigned char *)calloc(1, total);
    if (!out) return LRT_RESULT_OUT_OF_MEMORY;
    lrt_tri_file_header h;
    memset(&h, 0, sizeof(h));
    h.magic[0] = 'L';
    h.magic[1] = 'R';
    h.magic[2] = 'T';
    h.magic[3] = 'S';
    h.version = LRT_TRI_FILE_VERSION;
    h.endian = 0x01020304u;
    h.flags = (s->prim_kind == TRI_PRIM_CURVE ? 1u : 0u) |
              (s->quantized ? 2u : 0u) |
              (tri_vfmt(s) ? 4u : 0u) /* leaf blocks hold v0 v1 v2 (watertight) */ |
              (s->wbox_exact ? 8u : 0u) /* boxes exact on those vertices */;
    h.layout = (uint32_t)s->layout;
    h.prim_kind = (uint32_t)s->prim_kind;
    h.node_count = s->node_count;
    h.block_count = s->block_count;
    h.root = s->root;
    h.node_stride = (uint32_t)nstride;
    h.block_stride = (uint32_t)bstride;
    for (int a = 0; a < 3; a++) {
        h.root_lo[a] = s->root_lo[a];
        h.root_hi[a] = s->root_hi[a];
    }
    h.reserved0 = (uint32_t)s->point_type; /* point_type (0 for non-point) */
    h.node_offset = node_off;
    h.block_offset = block_off;
    h.file_size = total;
    h.aux_offset = aux_off;
    h.aux_size = aux_bytes;
    memcpy(out, &h, sizeof(h));
    memcpy(out + node_off, tri_scene_nodes_ptr(s), nodes_bytes);
    memcpy(out + block_off, s->blocks, blocks_bytes);
    if (aux_bytes) {
        lrt_tri_aux_header ah;
        ah.nloops = s->trim_nloops;
        ah.npts = (uint32_t)aux_npts;
        unsigned char *p = out + aux_off;
        memcpy(p, &ah, sizeof(ah));
        p += sizeof(ah);
#ifdef LRT_TRI_WATERTIGHT_TRI
        if (s->prim_kind == TRI_PRIM_TRI) {
            ah.nloops = 0;
            memcpy(p - sizeof(ah), &ah, sizeof(ah));
            tri_wblk_to_prims(s, (float *)(void *)p, aux_npts);
        } else
#endif
        {
        memcpy(p, s->trim_loop_off, (size_t)(s->trim_nloops + 1) * sizeof(uint32_t));
        p += (size_t)(s->trim_nloops + 1) * sizeof(uint32_t);
        memcpy(p, s->trim_pts, aux_npts * 2 * sizeof(float));
        }
    }
    *buf = out;
    *n = total;
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_scene_save_to_memory_edges(const lrt_tri_scene *s,
                                              void **buf, size_t *n) {
    lrt_result r = lrt_tri_scene_save_to_memory(s, buf, n);
    if (r != LRT_RESULT_OK) return r;
    lrt_tri_file_header h;
    memcpy(&h, *buf, sizeof(h));
    if (!(h.flags & 4u) || h.prim_kind != (uint32_t)TRI_PRIM_TRI) return r;
    const uint32_t w = h.layout;
    for (uint32_t b = 0; b < h.block_count; b++) {
        float *f = (float *)(void *)((unsigned char *)*buf + h.block_offset +
                                     (size_t)b * h.block_stride);
        for (uint32_t l = 0; l < w; l++)
            for (uint32_t a = 0; a < 3; a++) {
                f[(3 + a) * w + l] -= f[a * w + l]; /* e1 = v1 - v0 */
                f[(6 + a) * w + l] -= f[a * w + l]; /* e2 = v2 - v0 */
            }
    }
    h.flags &= ~(4u | 8u);
    h.aux_offset = 0;
    h.aux_size = 0;
    memcpy(*buf, &h, sizeof(h));
    return r;
}

lrt_result lrt_tri_scene_save(const lrt_tri_scene *s, const char *path) {
    if (!path) return LRT_RESULT_INVALID_ARGUMENT;
    void *buf;
    size_t n;
    lrt_result r = lrt_tri_scene_save_to_memory(s, &buf, &n);
    if (r != LRT_RESULT_OK) return r;
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(buf);
        return LRT_RESULT_INVALID_ARGUMENT;
    }
    size_t w = fwrite(buf, 1, n, fp);
    int ok = (fclose(fp) == 0);
    free(buf);
    return (w == n && ok) ? LRT_RESULT_OK : LRT_RESULT_OUT_OF_MEMORY;
}

static int tri_header_check(const lrt_tri_file_header *h, size_t n) {
    if (n < sizeof(*h)) return 1;
    if (h->magic[0] != 'L' || h->magic[1] != 'R' || h->magic[2] != 'T' ||
        h->magic[3] != 'S')
        return 1;
    if (h->version != 1u && h->version != 2u) return 1; /* v1 has no aux */
    if (h->endian != 0x01020304u) return 1;
    if (h->layout != 4 && h->layout != 8) return 1;
    uint32_t exp_bstride = tri_kind_block_stride((int)h->prim_kind, (int)h->layout);
    if (exp_bstride == 0) return 1; /* not a serializable prim_kind */
    int quantized = (h->flags & 2u) != 0;
#ifndef LRT_TRI_WATERTIGHT_TRI
    if (h->flags & 4u) return 1; /* vertex-format leaves need a watertight build */
#endif
    if (h->node_stride != tri_node_stride((int)h->layout, quantized)) return 1;
    if (h->block_stride != exp_bstride) return 1;
    if (h->file_size != (uint64_t)n) return 1;
    uint64_t nodes_bytes = (uint64_t)h->node_count * h->node_stride;
    uint64_t blocks_bytes = (uint64_t)h->block_count * h->block_stride;
    if (h->node_offset < sizeof(*h)) return 1;
    if (h->node_offset + nodes_bytes > h->block_offset) return 1;
    if (h->block_offset + blocks_bytes > h->file_size) return 1;
    if (h->aux_size) { /* v2 aux region must sit after blocks, within the file */
        /* overflow-safe bounds (aux_offset/aux_size are untrusted u64) */
        if (h->aux_size > h->file_size) return 1;
        if (h->aux_offset > h->file_size - h->aux_size) return 1;
        if (h->aux_offset < h->block_offset + blocks_bytes) return 1;
        if (h->aux_size < sizeof(lrt_tri_aux_header)) return 1;
    }
    return 0;
}

/* Build a scene from a header+payload buffer. copy=1 allocates and memcpys;
 * copy=0 points the scene into the (read-only) mapping at map_base. */
static lrt_tri_scene *tri_scene_from_buffer(const void *buf, size_t n, int copy,
                                            void *map_base, size_t map_size,
                                            lrt_result *err) {
    const lrt_tri_file_header *h = (const lrt_tri_file_header *)buf;
    if (tri_header_check(h, n)) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_scene *s = (lrt_tri_scene *)calloc(1, sizeof(*s));
    if (!s) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    s->layout = (int)h->layout;
    s->quantized = (h->flags & 2u) != 0;
    s->curve = (h->flags & 1u) != 0;
    s->prim_kind = (int)h->prim_kind;
    s->point_type = (int)h->reserved0;
    s->root = h->root;
    s->node_count = h->node_count;
    s->block_count = h->block_count;
    s->block_stride = h->block_stride;
    for (int a = 0; a < 3; a++) {
        s->root_lo[a] = h->root_lo[a];
        s->root_hi[a] = h->root_hi[a];
    }
    const unsigned char *base = (const unsigned char *)buf;
    const void *nodes_src = base + h->node_offset;
    const void *blocks_src = base + h->block_offset;
    size_t nodes_bytes = (size_t)h->node_count * h->node_stride;
    size_t blocks_bytes = (size_t)h->block_count * h->block_stride;
    if (copy) {
        void *nodes = tri_aligned_alloc(64, nodes_bytes ? nodes_bytes : 64);
        void *blocks = tri_aligned_alloc(64, blocks_bytes ? blocks_bytes : 64);
        if (!nodes || !blocks) {
            tri_aligned_free(nodes);
            tri_aligned_free(blocks);
            free(s);
            tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
            return NULL;
        }
        memcpy(nodes, nodes_src, nodes_bytes);
        memcpy(blocks, blocks_src, blocks_bytes);
        if (s->layout == 4)
            s->nodes4 = (lrt_bvh4_node *)nodes;
        else if (s->quantized)
            s->nodes8q = (lrt_bvh8q_node *)nodes;
        else
            s->nodes8 = (lrt_bvh8_node *)nodes;
        s->blocks = blocks;
        s->mem_mapped = 0;
    } else {
        if (s->layout == 4)
            s->nodes4 = (lrt_bvh4_node *)(void *)nodes_src;
        else if (s->quantized)
            s->nodes8q = (lrt_bvh8q_node *)(void *)nodes_src;
        else
            s->nodes8 = (lrt_bvh8_node *)(void *)nodes_src;
        s->blocks = (void *)blocks_src;
        s->mem_mapped = 1;
        s->map_base = map_base;
        s->map_size = map_size;
    }
    if (!tri_validate_refs(s)) {
        if (copy) {
            lrt_tri_scene_free(s); /* frees the copied nodes/blocks */
        } else {
            free(s); /* caller unmaps map_base */
        }
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    /* v2 aux region: trimmed-NURBS trim loops (always heap-owned, even for
     * mmap, so scene_free can release them uniformly). */
    if (s->prim_kind == TRI_PRIM_TRIMNURBS &&
        h->aux_size >= sizeof(lrt_tri_aux_header)) {
        const unsigned char *ap = (const unsigned char *)buf + h->aux_offset;
        lrt_tri_aux_header ah;
        memcpy(&ah, ap, sizeof(ah));
        /* size_t arithmetic (ah.nloops/npts are untrusted u32; +1 in u32 would
         * wrap). */
        size_t obytes = ((size_t)ah.nloops + 1u) * sizeof(uint32_t);
        size_t pbytes = (size_t)ah.npts * 2u * sizeof(float);
        if (ah.nloops > 0 &&
            sizeof(ah) + obytes + pbytes <= h->aux_size) {
            uint32_t *off = (uint32_t *)malloc(obytes);
            float *pts = (float *)malloc(pbytes);
            if (off && pts) {
                memcpy(off, ap + sizeof(ah), obytes);
                memcpy(pts, ap + sizeof(ah) + obytes, pbytes);
                /* validate the loop offsets: off[0]==0, non-decreasing, and
                 * off[nloops]==npts — otherwise tri_trim_inside would read out
                 * of the pts buffer on a crafted file. */
                int ok = (off[0] == 0u && off[ah.nloops] == ah.npts);
                for (uint32_t L = 0; ok && L < ah.nloops; L++)
                    if (off[L + 1] < off[L]) ok = 0;
                if (ok) {
                    s->trim_loop_off = off;
                    s->trim_pts = pts;
                    s->trim_nloops = ah.nloops;
                } else {
                    free(off);
                    free(pts); /* malformed trim: load as untrimmed */
                }
            } else {
                free(off);
                free(pts);
            }
        }
    }
#ifdef LRT_TRI_WATERTIGHT_TRI
    /* Vertex-format leaves (flag 4): the blocks already are the exact
     * vertices (also when mmapped, read-only). Legacy watertight files carry
     * edge blocks + the aux vertices: convert (heap) or keep a separate wblk
     * (mmap). Every leaf prim id must index inside the aux array, else the
     * file is treated as having none. */
    if (s->prim_kind == TRI_PRIM_TRI && (h->flags & 4u)) {
        s->wblk = (float *)s->blocks;
        s->wbox_exact = (h->flags & 8u) != 0;
    } else if (s->prim_kind == TRI_PRIM_TRI && (s->layout == 4 || s->layout == 8) &&
        h->aux_size >= sizeof(lrt_tri_aux_header)) {
        const unsigned char *ap = (const unsigned char *)buf + h->aux_offset;
        lrt_tri_aux_header ah;
        memcpy(&ah, ap, sizeof(ah));
        size_t vbytes = (size_t)ah.npts * 9u * sizeof(float);
        if (ah.nloops == 0 && ah.npts > 0 && sizeof(ah) + vbytes <= h->aux_size) {
            int ok = 1;
            for (uint32_t b = 0; ok && b < s->block_count; b++) {
                const float *f = tri_block_floats(s->blocks, b, s->layout);
                const uint32_t *ids = (const uint32_t *)(f + 9 * s->layout);
                for (int l = 0; l < s->layout; l++)
                    if (ids[l] != LRT_TRI_NO_HIT && ids[l] >= ah.npts) ok = 0;
            }
            float *wv = ok ? (float *)malloc(vbytes) : NULL;
            if (wv) {
                memcpy(wv, ap + sizeof(ah), vbytes);
                if (!s->original_ntris) s->original_ntris = ah.npts;
                if (!tri_build_wblk(s, wv, ah.npts)) {
                    if (s->wblk != (float *)s->blocks) free(s->wblk);
                    s->wblk = NULL;
                }
                free(wv);
            }
        }
    }
#endif
    /* Reconstruct the post-hit shade arrays from the leaf blocks so
     * lrt_tri_surface_normal / lrt_tri_curve_frame work on loaded/mmap scenes
     * (heap-owned even for mmap; freed uniformly by scene_free). */
    tri_build_shade_data(s);
    tri_set_kernel_name(s);
    tri_recompute_stats(s);
    tri_set_err(err, LRT_RESULT_OK);
    return s;
}

lrt_tri_scene *lrt_tri_scene_load_from_memory(const void *buf, size_t n,
                                              lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!buf) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    return tri_scene_from_buffer(buf, n, 1, NULL, 0, err);
}

lrt_tri_scene *lrt_tri_scene_load(const char *path, lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!path) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(fp);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    void *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (rd != (size_t)sz) {
        free(buf);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tri_scene *s = tri_scene_from_buffer(buf, (size_t)sz, 1, NULL, 0, err);
    free(buf);
    return s;
}

lrt_tri_scene *lrt_tri_scene_open_mmap(const char *path, lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!path) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
#if LRT_TRI_HAS_MMAP
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    struct stat stt;
    if (fstat(fd, &stt) != 0 || stt.st_size <= 0) {
        close(fd);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    size_t sz = (size_t)stt.st_size;
    void *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    lrt_tri_scene *s = tri_scene_from_buffer(m, sz, 0, m, sz, err);
    if (!s) munmap(m, sz);
    return s;
#else
    (void)path;
    tri_set_err(err, LRT_RESULT_NOT_BUILT);
    return NULL;
#endif
}

/* --------------------------------------------------------------------------
 * Refit: update triangle positions in place and recompute node bounds without
 * changing the tree topology. Relies on (a) leaf blocks storing the original
 * prim id per lane, and (b) the parent-before-child node order produced by the
 * collapse (so a single reverse-index pass recomputes bounds bottom-up).
 * ------------------------------------------------------------------------ */

/* AABB of a leaf reference, from its (already-updated) block vertices. */
static lrt_result tri_refit_propagate(lrt_tri_scene *s);

/* Expand [lo,hi] by the convex-hull box of npts control points stored SoA in a
 * BVH4 leaf block at `cp` (cp[component][lane]); used by surface refit. */
static inline void tri_cp_leaf_box(const float (*cp)[4], int npts, int lane,
                                   float lo[3], float hi[3]) {
    for (int p = 0; p < npts; p++)
        for (int a = 0; a < 3; a++) {
            float c = cp[p * 3 + a][lane];
            if (c < lo[a]) lo[a] = c;
            if (c > hi[a]) hi[a] = c;
        }
}

static void tri_leaf_box(const lrt_tri_scene *s, uint32_t ref, float lo[3],
                         float hi[3]) {
    lo[0] = lo[1] = lo[2] = TRI_INF_F;
    hi[0] = hi[1] = hi[2] = -TRI_INF_F;
    uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
    /* Surface leaves (BVH4): the prim box is the control-point hull. */
    if (s->prim_kind == TRI_PRIM_BILINEAR || s->prim_kind == TRI_PRIM_BEZPATCH) {
        for (uint32_t b = 0; b < nblk; b++) {
            const void *blk =
                (const char *)s->blocks + (size_t)(blk0 + b) * s->block_stride;
            if (s->prim_kind == TRI_PRIM_BILINEAR) {
                const lrt_quad4 *q = (const lrt_quad4 *)blk;
                for (int lane = 0; lane < 4; lane++) {
                    if (q->prim[lane] == LRT_TRI_NO_HIT) continue;
                    float c[4][3] = {{q->x0[lane], q->y0[lane], q->z0[lane]},
                                     {q->x1[lane], q->y1[lane], q->z1[lane]},
                                     {q->x2[lane], q->y2[lane], q->z2[lane]},
                                     {q->x3[lane], q->y3[lane], q->z3[lane]}};
                    for (int p = 0; p < 4; p++)
                        for (int a = 0; a < 3; a++) {
                            if (c[p][a] < lo[a]) lo[a] = c[p][a];
                            if (c[p][a] > hi[a]) hi[a] = c[p][a];
                        }
                }
            } else {
                const lrt_bezpatch4 *bp = (const lrt_bezpatch4 *)blk;
                for (int lane = 0; lane < 4; lane++)
                    if (bp->prim[lane] != LRT_TRI_NO_HIT)
                        tri_cp_leaf_box(bp->cp, 16, lane, lo, hi);
            }
        }
        return;
    }
    /* Ruled ribbon leaves (BVH4): box = union of the ribbon corner sets. */
    if (s->prim_kind == TRI_PRIM_RIBBON || s->prim_kind == TRI_PRIM_RFRIBBON ||
        s->prim_kind == TRI_PRIM_RIBBON3) {
        for (uint32_t b = 0; b < nblk; b++) {
            const void *blk =
                (const char *)s->blocks + (size_t)(blk0 + b) * s->block_stride;
            const uint32_t *prim =
                (const uint32_t *)((const char *)blk + s->block_stride -
                                   4u * sizeof(uint32_t));
            for (int lane = 0; lane < 4; lane++) {
                if (prim[lane] == LRT_TRI_NO_HIT) continue;
                float plo[3], phi[3];
                tri_ribbon_prim_aabb(s->prim_kind, blk, lane, plo, phi);
                for (int a = 0; a < 3; a++) {
                    if (plo[a] < lo[a]) lo[a] = plo[a];
                    if (phi[a] > hi[a]) hi[a] = phi[a];
                }
            }
        }
        return;
    }
    /* Linear curve leaves (BVH4): box = union of the two end spheres. */
    if (s->prim_kind == TRI_PRIM_RLCURVE || s->prim_kind == TRI_PRIM_FLATCURVE) {
        for (uint32_t b = 0; b < nblk; b++) {
            const void *blk =
                (const char *)s->blocks + (size_t)(blk0 + b) * s->block_stride;
            for (int lane = 0; lane < 4; lane++) {
                float p0[3], p1[3], r0, r1;
                uint32_t pid;
                if (s->prim_kind == TRI_PRIM_RLCURVE) {
                    const lrt_rlc4 *c = (const lrt_rlc4 *)blk;
                    pid = c->prim[lane];
                    p0[0] = c->p0x[lane]; p0[1] = c->p0y[lane]; p0[2] = c->p0z[lane];
                    p1[0] = c->p1x[lane]; p1[1] = c->p1y[lane]; p1[2] = c->p1z[lane];
                    r0 = c->r0[lane]; r1 = c->r1[lane];
                } else {
                    const lrt_flat4 *c = (const lrt_flat4 *)blk;
                    pid = c->prim[lane];
                    p0[0] = c->p0x[lane]; p0[1] = c->p0y[lane]; p0[2] = c->p0z[lane];
                    p1[0] = c->p1x[lane]; p1[1] = c->p1y[lane]; p1[2] = c->p1z[lane];
                    r0 = c->r0[lane]; r1 = c->r1[lane];
                }
                if (pid == LRT_TRI_NO_HIT) continue;
                float a0 = r0 > 0.0f ? r0 : 0.0f, a1 = r1 > 0.0f ? r1 : 0.0f;
                for (int a = 0; a < 3; a++) {
                    float l0 = tri_box_sub(p0[a], a0), l1 = tri_box_sub(p1[a], a1);
                    float h0 = tri_box_add(p0[a], a0), h1 = tri_box_add(p1[a], a1);
                    float plo = l0 < l1 ? l0 : l1;
                    float phi = h0 > h1 ? h0 : h1;
                    if (plo < lo[a]) lo[a] = plo;
                    if (phi > hi[a]) hi[a] = phi;
                }
            }
        }
        return;
    }
    int width = s->layout;
    for (uint32_t b = 0; b < nblk; b++) {
        const float *f = tri_block_floats(s->blocks, blk0 + b, width);
        const uint32_t *ids = (const uint32_t *)(f + 9 * width);
        for (int lane = 0; lane < width; lane++) {
            if (ids[lane] == LRT_TRI_NO_HIT) continue;
            float plo[3], phi[3];
            tri_leaf_prim_aabb(f, width, lane, plo, phi, tri_vfmt(s));
            for (int a = 0; a < 3; a++) {
                if (plo[a] < lo[a]) lo[a] = plo[a];
                if (phi[a] > hi[a]) hi[a] = phi[a];
            }
        }
    }
}

lrt_result lrt_tri_scene_refit(lrt_tri_scene *s, const float *vertices,
                               size_t ntris) {
    if (!s || !vertices || ntris == 0) return LRT_RESULT_INVALID_ARGUMENT;
    if (s->mem_mapped) return LRT_RESULT_INVALID_ARGUMENT; /* read-only */
    if (s->layout == 16) return LRT_RESULT_INVALID_ARGUMENT; /* BVH16: no refit */
    if (s->prim_kind != TRI_PRIM_TRI) return LRT_RESULT_INVALID_ARGUMENT;
    /* Validate: ntris must match the original triangle count. */
    if ((size_t)s->original_ntris != ntris)
        return LRT_RESULT_INVALID_ARGUMENT;
    /* Validate vertex finiteness - NaN/inf would corrupt BVH bounds. */
    {
        size_t i;
        for (i = 0; i < ntris * 9; i++) {
            if (!isfinite(vertices[i]))
                return LRT_RESULT_INVALID_ARGUMENT;
        }
    }
    const int width = s->layout;

    /* 1. Scatter new vertices into the leaf blocks by original prim id. */
    for (uint32_t bi = 0; bi < s->block_count; bi++) {
        float *f = (float *)(void *)tri_block_floats(s->blocks, bi, width);
        uint32_t *ids = (uint32_t *)(f + 9 * width);
        for (int lane = 0; lane < width; lane++) {
            uint32_t pid = ids[lane];
            if (pid == LRT_TRI_NO_HIT) continue;
            if ((size_t)pid >= ntris) return LRT_RESULT_INVALID_ARGUMENT;
            const float *v = &vertices[(size_t)pid * 9];
            f[0 * width + lane] = v[0];
            f[1 * width + lane] = v[1];
            f[2 * width + lane] = v[2];
            f[3 * width + lane] = v[3] - v[0];
            f[4 * width + lane] = v[4] - v[1];
            f[5 * width + lane] = v[5] - v[2];
            f[6 * width + lane] = v[6] - v[0];
            f[7 * width + lane] = v[7] - v[1];
            f[8 * width + lane] = v[8] - v[2];
        }
    }

#ifdef LRT_TRI_WATERTIGHT_TRI
    if (s->wblk && !tri_build_wblk(s, vertices, ntris)) return LRT_RESULT_OUT_OF_MEMORY;
#ifdef LRT_TRI_LEAF_BOX_EXACT
    /* the propagate below recomputes every box from the exact vertices */
    if (tri_vfmt(s) && !s->quantized && !s->qnode) s->wbox_exact = 1;
#endif
#endif
    /* 2. Recompute node bounds bottom-up (children have higher indices). */
    return tri_refit_propagate(s);
}

/* Recompute all node bounds (and the root box) bottom-up from the current leaf
 * geometry — the shared tail of triangle and surface refit. The leaf boxes come
 * from tri_leaf_box, which dispatches on prim_kind. */
static lrt_result tri_refit_propagate(lrt_tri_scene *s) {
    float root_lo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
    float root_hi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
    if (s->node_count == 0) {
        tri_leaf_box(s, s->root, root_lo, root_hi);
    } else {
        float *nlo = (float *)malloc((size_t)s->node_count * 3 * sizeof(float));
        float *nhi = (float *)malloc((size_t)s->node_count * 3 * sizeof(float));
        if (!nlo || !nhi) {
            free(nlo);
            free(nhi);
            return LRT_RESULT_OUT_OF_MEMORY;
        }
        for (uint32_t i = s->node_count; i-- > 0;) {
            const uint32_t *child;
            uint32_t nch;
            if (s->layout == 4) {
                child = s->nodes4[i].child;
                nch = s->nodes4[i].nchildren;
            } else if (s->quantized) {
                child = s->nodes8q[i].child;
                nch = s->nodes8q[i].nchildren;
            } else {
                child = s->nodes8[i].child;
                nch = s->nodes8[i].nchildren;
            }
            float slo[8][3], shi[8][3];
            float blo[3] = {TRI_INF_F, TRI_INF_F, TRI_INF_F};
            float bhi[3] = {-TRI_INF_F, -TRI_INF_F, -TRI_INF_F};
            for (uint32_t c = 0; c < nch; c++) {
                float clo[3], chi[3];
                if (TRI_REF_IS_LEAF(child[c])) {
                    tri_leaf_box(s, child[c], clo, chi);
                } else {
                    uint32_t M = TRI_REF_NODE(child[c]);
                    for (int a = 0; a < 3; a++) {
                        clo[a] = nlo[(size_t)M * 3 + a];
                        chi[a] = nhi[(size_t)M * 3 + a];
                    }
                }
                for (int a = 0; a < 3; a++) {
                    slo[c][a] = clo[a];
                    shi[c][a] = chi[a];
                    if (clo[a] < blo[a]) blo[a] = clo[a];
                    if (chi[a] > bhi[a]) bhi[a] = chi[a];
                }
            }
            if (s->layout == 4) {
                lrt_bvh4_node *w = &s->nodes4[i];
                for (uint32_t c = 0; c < nch; c++) {
                    w->lo_x[c] = slo[c][0]; w->lo_y[c] = slo[c][1]; w->lo_z[c] = slo[c][2];
                    w->hi_x[c] = shi[c][0]; w->hi_y[c] = shi[c][1]; w->hi_z[c] = shi[c][2];
                }
            } else if (s->quantized) {
                lrt_bvh8q_node *w = &s->nodes8q[i];
                float scale[3], inv_scale[3];
                for (int a = 0; a < 3; a++) {
                    w->org[a] = blo[a];
                    float ext = bhi[a] - blo[a];
                    scale[a] = ext > 0.0f ? (ext / 255.0f) * (1.0f + 4e-7f) : 0.0f;
                    inv_scale[a] = scale[a] > 0.0f ? 1.0f / scale[a] : 0.0f;
                    w->scale[a] = scale[a];
                }
                for (uint32_t c = 0; c < nch; c++) {
                    w->qlo_x[c] = tri_quantize_lo(slo[c][0], w->org[0], scale[0], inv_scale[0]);
                    w->qlo_y[c] = tri_quantize_lo(slo[c][1], w->org[1], scale[1], inv_scale[1]);
                    w->qlo_z[c] = tri_quantize_lo(slo[c][2], w->org[2], scale[2], inv_scale[2]);
                    w->qhi_x[c] = tri_quantize_hi(shi[c][0], w->org[0], scale[0], inv_scale[0]);
                    w->qhi_y[c] = tri_quantize_hi(shi[c][1], w->org[1], scale[1], inv_scale[1]);
                    w->qhi_z[c] = tri_quantize_hi(shi[c][2], w->org[2], scale[2], inv_scale[2]);
                }
            } else {
                lrt_bvh8_node *w = &s->nodes8[i];
                for (uint32_t c = 0; c < nch; c++) {
                    w->lo_x[c] = slo[c][0]; w->lo_y[c] = slo[c][1]; w->lo_z[c] = slo[c][2];
                    w->hi_x[c] = shi[c][0]; w->hi_y[c] = shi[c][1]; w->hi_z[c] = shi[c][2];
                }
            }
            for (int a = 0; a < 3; a++) {
                nlo[(size_t)i * 3 + a] = blo[a];
                nhi[(size_t)i * 3 + a] = bhi[a];
            }
        }
        if (TRI_REF_IS_LEAF(s->root)) {
            tri_leaf_box(s, s->root, root_lo, root_hi);
        } else {
            uint32_t rn = TRI_REF_NODE(s->root);
            for (int a = 0; a < 3; a++) {
                root_lo[a] = nlo[(size_t)rn * 3 + a];
                root_hi[a] = nhi[(size_t)rn * 3 + a];
            }
        }
        free(nlo);
        free(nhi);
    }
    for (int a = 0; a < 3; a++) {
        s->root_lo[a] = root_lo[a];
        s->root_hi[a] = root_hi[a];
    }
    return LRT_RESULT_OK;
}

lrt_result lrt_tri_surface_refit(lrt_tri_scene *s, const float *cps,
                                 size_t nprims) {
    if (!s || !cps || nprims == 0) return LRT_RESULT_INVALID_ARGUMENT;
    if (s->mem_mapped) return LRT_RESULT_INVALID_ARGUMENT; /* read-only */
    /* Only the direct-control-point patches refit: bilinear (12 floats/patch:
     * q00 q10 q11 q01) and bicubic Bezier (48 floats/patch). NURBS leaves are
     * extracted rational patches with no 1:1 map back to the input net. */
    if (s->prim_kind != TRI_PRIM_BILINEAR && s->prim_kind != TRI_PRIM_BEZPATCH)
        return LRT_RESULT_INVALID_ARGUMENT;

    /* 1. Scatter new control points into the leaf blocks by prim id. */
    for (uint32_t bi = 0; bi < s->block_count; bi++) {
        void *blk = (char *)s->blocks + (size_t)bi * s->block_stride;
        if (s->prim_kind == TRI_PRIM_BILINEAR) {
            lrt_quad4 *q = (lrt_quad4 *)blk;
            for (int lane = 0; lane < 4; lane++) {
                uint32_t pid = q->prim[lane];
                if (pid == LRT_TRI_NO_HIT) continue;
                if ((size_t)pid >= nprims) return LRT_RESULT_INVALID_ARGUMENT;
                const float *c = &cps[(size_t)pid * 12];
                q->x0[lane] = c[0];  q->y0[lane] = c[1];  q->z0[lane] = c[2];
                q->x1[lane] = c[3];  q->y1[lane] = c[4];  q->z1[lane] = c[5];
                q->x2[lane] = c[6];  q->y2[lane] = c[7];  q->z2[lane] = c[8];
                q->x3[lane] = c[9];  q->y3[lane] = c[10]; q->z3[lane] = c[11];
            }
        } else {
            lrt_bezpatch4 *bp = (lrt_bezpatch4 *)blk;
            for (int lane = 0; lane < 4; lane++) {
                uint32_t pid = bp->prim[lane];
                if (pid == LRT_TRI_NO_HIT) continue;
                if ((size_t)pid >= nprims) return LRT_RESULT_INVALID_ARGUMENT;
                const float *c = &cps[(size_t)pid * 48];
                for (int k = 0; k < 48; k++) bp->cp[k][lane] = c[k];
            }
        }
    }

    /* 2. Refresh the per-prim shade cache (control points changed). */
    free(s->shade_cps);
    free(s->shade_dom);
    s->shade_cps = NULL;
    s->shade_dom = NULL;
    s->shade_nprims = 0;
    s->shade_stride = 0;
    tri_build_shade_data(s);

    /* 3. Recompute node bounds bottom-up from the new control-point hulls. */
    return tri_refit_propagate(s);
}

lrt_result lrt_curve_refit(lrt_tri_scene *s, const lrt_hair_strands *strands) {
    if (!s || !strands || !strands->points || !strands->strand_first ||
        !strands->strand_count)
        return LRT_RESULT_INVALID_ARGUMENT;
    if (s->mem_mapped) return LRT_RESULT_INVALID_ARGUMENT; /* read-only */
    const int is_rl = (s->prim_kind == TRI_PRIM_RLCURVE);
    if (!is_rl && s->prim_kind != TRI_PRIM_FLATCURVE)
        return LRT_RESULT_INVALID_ARGUMENT;

    const float *P = strands->points;
    const float *R = strands->radius;
    const float CR = strands->constant_radius;
    const uint32_t *sf = strands->strand_first;
    const uint32_t *scnt = strands->strand_count;
    const size_t npts = strands->npoints;

    /* Re-derive segments in the canonical prim order (sequential write index ==
     * prim id), identical to lrt_roundcurve/flatcurve_scene_build. The segment
     * topology must be unchanged from the original build (same count). */
    size_t nseg = 0;
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        if ((size_t)first + (size_t)cnt > npts)
            return LRT_RESULT_INVALID_ARGUMENT;
        nseg += (size_t)(cnt - 1u);
    }
    if (nseg == 0 || nseg != s->shade_nprims) return LRT_RESULT_INVALID_ARGUMENT;

    tri_rlcseg *segs = (tri_rlcseg *)malloc(nseg * sizeof(tri_rlcseg));
    if (!segs) return LRT_RESULT_OUT_OF_MEMORY;
    const float INF = TRI_INF_F;
    int bad = 0;
    size_t w = 0;
    for (size_t i = 0; i < strands->nstrands; i++) {
        uint32_t first = sf[i], cnt = scnt[i];
        if (cnt < 2) continue;
        for (uint32_t j = 0; j + 1u < cnt; j++, w++) {
            tri_rlcseg *rs = &segs[w];
            uint32_t i0 = first + j, i1 = first + j + 1u;
            float r0 = R ? R[i0] : CR, r1 = R ? R[i1] : CR;
            for (int a = 0; a < 3; a++) {
                rs->p0[a] = P[(size_t)i0 * 3 + a];
                rs->p1[a] = P[(size_t)i1 * 3 + a];
            }
            rs->r0 = r0;
            rs->r1 = r1;
            if (j > 0u) {
                uint32_t il = first + j - 1u;
                for (int a = 0; a < 3; a++) rs->pL[a] = P[(size_t)il * 3 + a];
                rs->rL = R ? R[il] : CR;
            } else {
                rs->pL[0] = rs->pL[1] = rs->pL[2] = INF;
                rs->rL = 0.0f;
            }
            if (j + 2u < cnt) {
                uint32_t ir = first + j + 2u;
                for (int a = 0; a < 3; a++) rs->pR[a] = P[(size_t)ir * 3 + a];
                rs->rR = R ? R[ir] : CR;
            } else {
                rs->pR[0] = rs->pR[1] = rs->pR[2] = INF;
                rs->rR = 0.0f;
            }
            for (int a = 0; a < 3; a++)
                if (!isfinite(rs->p0[a]) || !isfinite(rs->p1[a])) bad = 1;
            if (!isfinite(r0) || !isfinite(r1) || (r0 <= 0.0f && r1 <= 0.0f))
                bad = 1;
        }
    }
    if (bad) {
        free(segs);
        return LRT_RESULT_INVALID_BOUNDS;
    }

    /* Scatter the new segment data into the leaf blocks by prim id. */
    for (uint32_t bi = 0; bi < s->block_count; bi++) {
        void *blk = (char *)s->blocks + (size_t)bi * s->block_stride;
        for (int lane = 0; lane < 4; lane++) {
            uint32_t pid =
                is_rl ? ((lrt_rlc4 *)blk)->prim[lane] : ((lrt_flat4 *)blk)->prim[lane];
            if (pid == LRT_TRI_NO_HIT) continue;
            if ((size_t)pid >= nseg) {
                free(segs);
                return LRT_RESULT_INVALID_ARGUMENT;
            }
            const tri_rlcseg *rs = &segs[pid];
            if (is_rl) {
                lrt_rlc4 *c = (lrt_rlc4 *)blk;
                c->p0x[lane] = rs->p0[0]; c->p0y[lane] = rs->p0[1]; c->p0z[lane] = rs->p0[2];
                c->r0[lane] = rs->r0;
                c->p1x[lane] = rs->p1[0]; c->p1y[lane] = rs->p1[1]; c->p1z[lane] = rs->p1[2];
                c->r1[lane] = rs->r1;
                c->pLx[lane] = rs->pL[0]; c->pLy[lane] = rs->pL[1]; c->pLz[lane] = rs->pL[2];
                c->rL[lane] = rs->rL;
                c->pRx[lane] = rs->pR[0]; c->pRy[lane] = rs->pR[1]; c->pRz[lane] = rs->pR[2];
                c->rR[lane] = rs->rR;
            } else {
                lrt_flat4 *c = (lrt_flat4 *)blk;
                c->p0x[lane] = rs->p0[0]; c->p0y[lane] = rs->p0[1]; c->p0z[lane] = rs->p0[2];
                c->r0[lane] = rs->r0;
                c->p1x[lane] = rs->p1[0]; c->p1y[lane] = rs->p1[1]; c->p1z[lane] = rs->p1[2];
                c->r1[lane] = rs->r1;
            }
        }
    }
    free(segs);

    /* Refresh the per-segment shade cache, then recompute node bounds. */
    if (!s->shade_slot) { /* a compacted scene reads the updated leaves */
        free(s->shade_cps);
        s->shade_cps = NULL;
        s->shade_nprims = 0;
        s->shade_stride = 0;
        tri_build_shade_data(s);
    }
    return tri_refit_propagate(s);
}

/* Shared ribbon refit: `vals` holds nseg packed segments in the shade order
 * (p0,p1,p2[,p3],w0,w1 for the oriented kinds; p0,p1,p2,r0,r1 for the
 * ray-facing one) and is scattered into the leaf blocks by prim id. */
static lrt_result tri_ribbon_refit_common(lrt_tri_scene *s, int kind,
                                          const float *vals, size_t nseg,
                                          int stride) {
    if (!s || !vals || nseg == 0) return LRT_RESULT_INVALID_ARGUMENT;
    if (s->mem_mapped) return LRT_RESULT_INVALID_ARGUMENT; /* read-only */
    if (s->prim_kind != kind) return LRT_RESULT_INVALID_ARGUMENT;
    if ((size_t)s->original_ntris != nseg) return LRT_RESULT_INVALID_ARGUMENT;
    for (size_t i = 0; i < nseg * (size_t)stride; i++)
        if (!isfinite(vals[i])) return LRT_RESULT_INVALID_BOUNDS;

    for (uint32_t bi = 0; bi < s->block_count; bi++) {
        char *blk = (char *)s->blocks + (size_t)bi * s->block_stride;
        const uint32_t *prim =
            (const uint32_t *)(blk + s->block_stride - 4u * sizeof(uint32_t));
        for (int lane = 0; lane < 4; lane++) {
            uint32_t pid = prim[lane];
            if (pid == LRT_TRI_NO_HIT) continue;
            if ((size_t)pid >= nseg) return LRT_RESULT_INVALID_ARGUMENT;
            const float *v = &vals[(size_t)pid * (size_t)stride];
            if (kind == TRI_PRIM_RIBBON) {
                lrt_ribbon4 *b = (lrt_ribbon4 *)blk;
                TRI_SET_LANE3(b, p0, lane, v);
                TRI_SET_LANE3(b, p1, lane, v + 3);
                TRI_SET_LANE3(b, p2, lane, v + 6);
                TRI_SET_LANE3(b, w0, lane, v + 9);
                TRI_SET_LANE3(b, w1, lane, v + 12);
            } else if (kind == TRI_PRIM_RFRIBBON) {
                lrt_rfribbon4 *b = (lrt_rfribbon4 *)blk;
                TRI_SET_LANE3(b, p0, lane, v);
                TRI_SET_LANE3(b, p1, lane, v + 3);
                TRI_SET_LANE3(b, p2, lane, v + 6);
                b->r0[lane] = v[9];
                b->r1[lane] = v[10];
            } else {
                lrt_ribbon3_4 *b = (lrt_ribbon3_4 *)blk;
                TRI_SET_LANE3(b, p0, lane, v);
                TRI_SET_LANE3(b, p1, lane, v + 3);
                TRI_SET_LANE3(b, p2, lane, v + 6);
                TRI_SET_LANE3(b, p3, lane, v + 9);
                TRI_SET_LANE3(b, w0, lane, v + 12);
                TRI_SET_LANE3(b, w1, lane, v + 15);
            }
        }
    }
    /* Refresh the per-prim shade cache, then recompute node bounds. */
    if (!s->shade_slot) { /* a compacted scene reads the updated leaves */
        free(s->shade_cps);
        free(s->shade_dom);
        s->shade_cps = NULL;
        s->shade_dom = NULL;
        s->shade_nprims = 0;
        s->shade_stride = 0;
        tri_build_shade_data(s);
    }
    return tri_refit_propagate(s);
}

lrt_result lrt_ribbon_refit(lrt_tri_scene *s, const lrt_ribbon_segments *segs) {
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->w0 ||
        !segs->w1 || segs->nseg == 0)
        return LRT_RESULT_INVALID_ARGUMENT;
    size_t nseg = segs->nseg;
    float *vals = (float *)malloc(nseg * 15 * sizeof(float));
    if (!vals) return LRT_RESULT_OUT_OF_MEMORY;
    for (size_t i = 0; i < nseg; i++)
        for (int a = 0; a < 3; a++) {
            vals[i * 15 + 0 + a] = segs->p0[i * 3 + a];
            vals[i * 15 + 3 + a] = segs->p1[i * 3 + a];
            vals[i * 15 + 6 + a] = segs->p2[i * 3 + a];
            vals[i * 15 + 9 + a] = segs->w0[i * 3 + a];
            vals[i * 15 + 12 + a] = segs->w1[i * 3 + a];
        }
    lrt_result res = tri_ribbon_refit_common(s, TRI_PRIM_RIBBON, vals, nseg, 15);
    free(vals);
    return res;
}

lrt_result lrt_rfribbon_refit(lrt_tri_scene *s,
                              const lrt_rfribbon_segments *segs) {
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->r0 ||
        !segs->r1 || segs->nseg == 0)
        return LRT_RESULT_INVALID_ARGUMENT;
    size_t nseg = segs->nseg;
    float *vals = (float *)malloc(nseg * 11 * sizeof(float));
    if (!vals) return LRT_RESULT_OUT_OF_MEMORY;
    for (size_t i = 0; i < nseg; i++) {
        for (int a = 0; a < 3; a++) {
            vals[i * 11 + 0 + a] = segs->p0[i * 3 + a];
            vals[i * 11 + 3 + a] = segs->p1[i * 3 + a];
            vals[i * 11 + 6 + a] = segs->p2[i * 3 + a];
        }
        vals[i * 11 + 9] = segs->r0[i] > 0.0f ? segs->r0[i] : 0.0f;
        vals[i * 11 + 10] = segs->r1[i] > 0.0f ? segs->r1[i] : 0.0f;
    }
    lrt_result res =
        tri_ribbon_refit_common(s, TRI_PRIM_RFRIBBON, vals, nseg, 11);
    free(vals);
    return res;
}

lrt_result lrt_ribbon3_refit(lrt_tri_scene *s,
                             const lrt_ribbon3_segments *segs) {
    if (!segs || !segs->p0 || !segs->p1 || !segs->p2 || !segs->p3 ||
        !segs->w0 || !segs->w1 || segs->nseg == 0)
        return LRT_RESULT_INVALID_ARGUMENT;
    size_t nseg = segs->nseg;
    float *vals = (float *)malloc(nseg * 18 * sizeof(float));
    if (!vals) return LRT_RESULT_OUT_OF_MEMORY;
    for (size_t i = 0; i < nseg; i++)
        for (int a = 0; a < 3; a++) {
            vals[i * 18 + 0 + a] = segs->p0[i * 3 + a];
            vals[i * 18 + 3 + a] = segs->p1[i * 3 + a];
            vals[i * 18 + 6 + a] = segs->p2[i * 3 + a];
            vals[i * 18 + 9 + a] = segs->p3[i * 3 + a];
            vals[i * 18 + 12 + a] = segs->w0[i * 3 + a];
            vals[i * 18 + 15 + a] = segs->w1[i * 3 + a];
        }
    lrt_result res =
        tri_ribbon_refit_common(s, TRI_PRIM_RIBBON3, vals, nseg, 18);
    free(vals);
    return res;
}


/* --------------------------------------------------------------------------
 * Instancing / TLAS: a BVH4 over instance world-AABBs; each leaf transforms
 * the ray into a BLAS's object space (dir NOT renormalized, so the parameter t
 * stays in world units) and queries the BLAS.
 * ------------------------------------------------------------------------ */

typedef struct lrt_instance_int {
    float obj2world[12];
    float world2obj[12];
    uint32_t blas_id, instance_id, mask, degenerate;
} lrt_instance_int;

struct lrt_tlas {
    lrt_bvh4_node *nodes;
    uint32_t node_count, node_cap;
    uint32_t root;
    uint32_t *inst_refs;
    uint32_t inst_ref_count, inst_ref_cap;
    lrt_instance_int *insts;       /* NULL when built over placements */
    const lrt_placement *places;   /* borrowed */
    size_t ninsts;
    lrt_tri_scene **blas; /* owned copy of the pointer array (scenes not owned) */
    size_t nblas;
    /* LEAF_BOX_EXACT: max instance alpha and the root half-extent per axis
     * (|coord| bound of every instance box), for the per-ray TLAS dilation. */
    float alpha_max;
    float root_r[3];
};

/* out = inverse of the 3x4 affine m (row-major). Returns 0 if (near-)singular. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline)) /* one rounding for stored and on-the-fly inverses */
#endif
static int tlas_affine_invert(const float m[12], float out[12]) {
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8],
          h = m[9], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!(fabsf(det) > 1e-20f)) return 0;
    float inv = 1.0f / det;
    float L[9];
    L[0] = (e * i - f * h) * inv;
    L[1] = -(b * i - c * h) * inv;
    L[2] = (b * f - c * e) * inv;
    L[3] = -(d * i - f * g) * inv;
    L[4] = (a * i - c * g) * inv;
    L[5] = -(a * f - c * d) * inv;
    L[6] = (d * h - e * g) * inv;
    L[7] = -(a * h - b * g) * inv;
    L[8] = (a * e - b * d) * inv;
    float t0 = m[3], t1 = m[7], t2 = m[11];
    out[0] = L[0]; out[1] = L[1]; out[2] = L[2];
    out[3] = -(L[0] * t0 + L[1] * t1 + L[2] * t2);
    out[4] = L[3]; out[5] = L[4]; out[6] = L[5];
    out[7] = -(L[3] * t0 + L[4] * t1 + L[5] * t2);
    out[8] = L[6]; out[9] = L[7]; out[10] = L[8];
    out[11] = -(L[6] * t0 + L[7] * t1 + L[8] * t2);
    return 1;
}

static inline void tlas_xform_point(const float m[12], const float p[3],
                                    float out[3]) {
    for (int a = 0; a < 3; a++)
        out[a] = m[a * 4 + 0] * p[0] + m[a * 4 + 1] * p[1] +
                 m[a * 4 + 2] * p[2] + m[a * 4 + 3];
}
static inline void tlas_xform_vec(const float m[12], const float v[3],
                                  float out[3]) {
    for (int a = 0; a < 3; a++)
        out[a] = m[a * 4 + 0] * v[0] + m[a * 4 + 1] * v[1] + m[a * 4 + 2] * v[2];
}

#ifdef LRT_TRI_LEAF_BOX_EXACT
/* Round a nonnegative double up / a double down to float. */
static inline float tri_d2f_up(double x) {
    float f = (float)x;
    if ((double)f < x) f = nextafterf(f, TRI_INF_F);
    return f;
}
static inline float tri_d2f_down(double x) {
    float f = (float)x;
    if ((double)f > x) f = nextafterf(f, -TRI_INF_F);
    return f;
}
/* Per-instance margin coefficients (formal: TwoLevel.world_near_obj,
 * hres_of_entries, xform_point_err_simple / xform_vec_err_simple):
 *   rho   >= max |(L_A L_W - I)_kj|,   sigma >= max |(L_A c_W + c_A)_k|
 *   P_kl = sum_j |A_kj||W_jl|,         q_k = sum_j |A_kj||c_Wj|
 *   alpha = rho + 5u max P,            beta = sigma + 5u max q
 * Float products are exact in double; each double sum of <= 4 terms is off by
 * at most 4*2^-53 times the sum of |terms|, which is added. */
static void tlas_instance_margin(const float A[12], const float W[12],
                                 float *alpha, float *beta) {
    const double ue = 4.0 * 0x1p-53, u5 = 5.0 * 0x1p-24;
    double rho = 0.0, sigma = 0.0, pmax = 0.0, qmax = 0.0;
    for (int k = 0; k < 3; k++) {
        for (int l = 0; l < 3; l++) {
            double sum = 0.0, mag = 0.0, pk = 0.0;
            for (int j = 0; j < 3; j++) {
                double pr = (double)A[k * 4 + j] * (double)W[j * 4 + l];
                sum += pr;
                mag += fabs(pr);
                pk += fabs((double)A[k * 4 + j]) * fabs((double)W[j * 4 + l]);
            }
            if (k == l) { sum -= 1.0; mag += 1.0; }
            double r = fabs(sum) + ue * mag;
            if (r > rho) rho = r;
            if (pk > pmax) pmax = pk;
        }
        double v = (double)A[k * 4 + 3], mag = fabs(v), q = 0.0;
        for (int j = 0; j < 3; j++) {
            double pr = (double)A[k * 4 + j] * (double)W[j * 4 + 3];
            v += pr;
            mag += fabs(pr);
            q += fabs(pr);
        }
        double sg = fabs(v) + ue * mag;
        if (sg > sigma) sigma = sg;
        if (q > qmax) qmax = q;
    }
    /* + an absolute floor for subnormal products (outside the relative model) */
    *alpha = tri_d2f_up((rho + u5 * pmax) * (1.0 + 0x1p-40));
    *beta = tri_d2f_up((sigma + u5 * qmax) * (1.0 + 0x1p-40) + 1e-36);
}
/* Per-ray dilation state: margin(s) = a + b |s| with |s| <= smax_geo. */
typedef struct tlas_dil {
    double a, b, sgeo;
} tlas_dil;
static inline void tlas_dil_setup(const lrt_tlas *t, const lrt_ray *ray, tlas_dil *dl) {
    double on = fabs((double)ray->org[0]) + fabs((double)ray->org[1]) + fabs((double)ray->org[2]);
    double dn = fabs((double)ray->dir[0]) + fabs((double)ray->dir[1]) + fabs((double)ray->dir[2]);
    double al = (double)t->alpha_max * (1.0 + 0x1p-50);
    dl->a = al * on * (1.0 + 0x1p-50);
    dl->b = al * dn * (1.0 + 0x1p-50);
    /* TwoLevel.s_bound on the dominant axis: |s| <= (|o_k| + R_k + a)/(|d_k| - b) */
    int k = 0;
    for (int j = 1; j < 3; j++)
        if (fabs((double)ray->dir[j]) > fabs((double)ray->dir[k])) k = j;
    double dk = fabs((double)ray->dir[k]);
    dl->sgeo = INFINITY;
    if (dl->b < dk)
        dl->sgeo = (fabs((double)ray->org[k]) + (double)t->root_r[k] + dl->a) /
                   (dk - dl->b) * (1.0 + 0x1p-48);
}
/* Shifted origins for the dilated box test: with oL = org + m' and oH = org - m'
 * (both rounded outward, i.e. oL >= org + m, oH <= org - m), the slab terms
 * (lo - oL) * sinv and (hi - oH) * sinv are the usual robust slab arithmetic
 * for the planes lo - (oL - org) <= lo - m and hi + (org - oH) >= hi + m, so
 * the slab conservativity argument applies unchanged to the dilated box. The
 * margin m covers |s| <= max(|tmin|, best) (capped by sgeo). */
static inline void tlas_dil_origins(const tlas_dil *dl, const lrt_ray *ray, float best,
                                    float oL[3], float oH[3]) {
    double sm = fabs((double)ray->tmin) > fabs((double)best) ? fabs((double)ray->tmin)
                                                              : fabs((double)best);
    if (dl->sgeo < sm) sm = dl->sgeo;
    double m = dl->a + dl->b * sm;
    /* fl(org + mf) >= org + mf - u(|org| + mf) >= org + m once
     * mf >= (m + 2u|org|)(1 + 2^-20) (the factor also covers the double->float
     * conversion of mf); symmetric for org - mf. */
    for (int k = 0; k < 3; k++) {
        double mk = (m + 0x1p-23 * fabs((double)ray->org[k]) + 1e-37) * (1.0 + 0x1p-20);
        if (!(mk < 1e38)) {
            oL[k] = TRI_INF_F;
            oH[k] = -TRI_INF_F;
            continue;
        }
        float mf = (float)mk;
        oL[k] = ray->org[k] + mf;
        oH[k] = ray->org[k] - mf;
    }
}
static inline int tlas_slab_dil(const lrt_bvh4_node *n, int i, const tri_ray_ctx *rc,
                                const float oL[3], const float oH[3], float t_best,
                                float *tnear_out) {
#ifdef LRT_TRI_SLAB_ROBUST
    float tlx = (n->lo_x[i] - oL[0]) * rc->sinv[0];
    float thx = (n->hi_x[i] - oH[0]) * rc->sinv[0];
    float tly = (n->lo_y[i] - oL[1]) * rc->sinv[1];
    float thy = (n->hi_y[i] - oH[1]) * rc->sinv[1];
    float tlz = (n->lo_z[i] - oL[2]) * rc->sinv[2];
    float thz = (n->hi_z[i] - oH[2]) * rc->sinv[2];
    float tnx = tri_minf(thx, tlx), tfx = tri_maxf(tlx, thx);
    float tny = tri_minf(thy, tly), tfy = tri_maxf(tly, thy);
    float tnz = tri_minf(thz, tlz), tfz = tri_maxf(tlz, thz);
#else
    float tlx = (n->lo_x[i] - oL[0]) * rc->invd[0];
    float thx = (n->hi_x[i] - oH[0]) * rc->invd[0];
    float tly = (n->lo_y[i] - oL[1]) * rc->invd[1];
    float thy = (n->hi_y[i] - oH[1]) * rc->invd[1];
    float tlz = (n->lo_z[i] - oL[2]) * rc->invd[2];
    float thz = (n->hi_z[i] - oH[2]) * rc->invd[2];
    float tnx = tri_minf(tlx, thx), tfx = tri_maxf(tlx, thx);
    float tny = tri_minf(tly, thy), tfy = tri_maxf(tly, thy);
    float tnz = tri_minf(tlz, thz), tfz = tri_maxf(tlz, thz);
#endif
    float tnear = tri_maxf(tri_maxf(tnx, tny), tri_maxf(tnz, rc->tmin));
    float tfar = tri_minf(tri_minf(tfx, tfy), tri_minf(tfz, t_best));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = tfar * TRI_SLAB_K;
#endif
    *tnear_out = tnear;
    return tnear <= tfar;
}
#endif

/* World AABB of an object-space box transformed by m (8 corners). */
static void tlas_transform_aabb(const float m[12], const float olo[3],
                                const float ohi[3], float wlo[3], float whi[3]) {
    wlo[0] = wlo[1] = wlo[2] = TRI_INF_F;
    whi[0] = whi[1] = whi[2] = -TRI_INF_F;
    for (int k = 0; k < 8; k++) {
        float c[3] = {(k & 1) ? ohi[0] : olo[0], (k & 2) ? ohi[1] : olo[1],
                      (k & 4) ? ohi[2] : olo[2]};
        float w[3];
        tlas_xform_point(m, c, w);
        for (int a = 0; a < 3; a++) {
#ifdef LRT_TRI_LEAF_BOX_EXACT
            /* fl(m0 c0 + m1 c1 + m2 c2 + m3) is within u*(sum |products| +
             * sum |partial sums|) of the exact corner (TwoLevel.xform_point_err);
             * cancellation makes that many ulps of w. Widen by 4u times the bound
             * (covers the bound's own rounding and the outward subtraction),
             * so the box contains the exact affine image of the BLAS box
             * (TwoLevel.aff_in_corner_box; checked exactly by tlascheck). */
            const float *r = &m[a * 4];
            float p0 = r[0] * c[0], p1 = r[1] * c[1], p2 = r[2] * c[2];
            float s1 = p0 + p1, s2 = s1 + p2;
            float e = (fabsf(p0) + fabsf(p1) + fabsf(p2) + fabsf(s1) + fabsf(s2) + fabsf(w[a])) *
                          0x1p-22f + 1e-30f;
            float lo = w[a] - e, hi = w[a] + e;
#else
            float lo = w[a], hi = w[a];
#endif
            if (lo < wlo[a]) wlo[a] = lo;
            if (hi > whi[a]) whi[a] = hi;
        }
    }
}

typedef struct tlas_collapse_ctx {
    lrt_tlas *t;
    tri_build_ctx *bc;
    uint32_t node_cap, ref_cap;
    int failed;
} tlas_collapse_ctx;

static uint32_t tlas_emit_leaf(tlas_collapse_ctx *cc, const tri_bnode *bn) {
    uint32_t count = bn->count;
    if (count > 15u || cc->t->inst_ref_count + count > cc->ref_cap) {
        cc->failed = 1;
        return TRI_REF_LEAF_BIT;
    }
    uint32_t first = cc->t->inst_ref_count;
    for (uint32_t k = 0; k < count; k++)
        cc->t->inst_refs[cc->t->inst_ref_count++] = cc->bc->indices[bn->a + k];
    return TRI_MAKE_LEAF_REF(first, count);
}

static uint32_t tlas_collapse(tlas_collapse_ctx *cc, uint32_t b_idx) {
    if (cc->failed) return 0;
    const tri_bnode *bn = &cc->bc->bnodes[b_idx];
    if (bn->count > 0) return tlas_emit_leaf(cc, bn);
    uint32_t set[4];
    int n = 0;
    set[n++] = bn->a;
    set[n++] = bn->b;
    while (n < 4) {
        int expand = -1;
        float best_area = -1.0f;
        for (int i = 0; i < n; i++) {
            const tri_bnode *m = &cc->bc->bnodes[set[i]];
            if (m->count > 0) continue;
            float area = tri_surface_area(m->lo, m->hi);
            if (area > best_area) {
                best_area = area;
                expand = i;
            }
        }
        if (expand < 0) break;
        const tri_bnode *m = &cc->bc->bnodes[set[expand]];
        set[expand] = m->a;
        set[n++] = m->b;
    }
    if (cc->t->node_count >= cc->node_cap) {
        cc->failed = 1;
        return 0;
    }
    uint32_t node_idx = cc->t->node_count++;
    lrt_bvh4_node *w = &cc->t->nodes[node_idx];
    memset(w, 0, sizeof(*w));
    for (int i = 0; i < 4; i++) {
        w->lo_x[i] = w->lo_y[i] = w->lo_z[i] = TRI_INF_F;
        w->hi_x[i] = w->hi_y[i] = w->hi_z[i] = TRI_INF_F;
    }
    w->nchildren = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        const tri_bnode *m = &cc->bc->bnodes[set[i]];
        lrt_bvh4_node *wn = &cc->t->nodes[node_idx];
        wn->lo_x[i] = m->lo[0]; wn->lo_y[i] = m->lo[1]; wn->lo_z[i] = m->lo[2];
        wn->hi_x[i] = m->hi[0]; wn->hi_y[i] = m->hi[1]; wn->hi_z[i] = m->hi[2];
        uint32_t ref = tlas_collapse(cc, set[i]);
        cc->t->nodes[node_idx].child[i] = ref;
    }
    w = &cc->t->nodes[node_idx];
    for (int oct = 0; oct < 8; oct++) {
        float key[4];
        uint8_t order[4];
        for (int i = 0; i < n; i++) {
            float cx = 0.5f * (w->lo_x[i] + w->hi_x[i]);
            float cy = 0.5f * (w->lo_y[i] + w->hi_y[i]);
            float cz = 0.5f * (w->lo_z[i] + w->hi_z[i]);
            key[i] = (oct & 1 ? -cx : cx) + (oct & 2 ? -cy : cy) +
                     (oct & 4 ? -cz : cz);
            order[i] = (uint8_t)i;
        }
        for (int i = 1; i < n; i++) {
            uint8_t oi = order[i];
            float ki = key[oi];
            int j = i;
            while (j > 0 && key[order[j - 1]] > ki) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = oi;
        }
        uint8_t pmask = 0;
        for (int i = 0; i < n; i++) pmask |= (uint8_t)(order[i] << (2 * i));
        for (int i = n; i < 4; i++) pmask |= (uint8_t)(i << (2 * i));
        w->perm[oct] = pmask;
    }
    return TRI_MAKE_NODE_REF(node_idx);
}

/* Instance i; one built over placements is put together in tmp, with its
 * inverse (made by the code that fills t->insts, so the hits are the same). */
static inline const lrt_instance_int *tlas_inst(const lrt_tlas *t, uint32_t i,
                                                lrt_instance_int *tmp) {
    if (t->insts) return &t->insts[i];
    const lrt_placement *p = &t->places[i];
    tmp->blas_id = p->blas_id;
    tmp->instance_id = i;
    tmp->mask = 0xFFFFFFFFu;
    tmp->degenerate = tlas_affine_invert(p->obj2world, tmp->world2obj) ? 0u : 1u;
    return tmp;
}

#if LRT_TRI_HAS_SSE4 && !LRT_TRI_NEON_SHIM && !defined(__FMA__)
#define TLAS_SIMD_INVERT 1 /* no FMA: contraction would round differently */
/* a.yxx * b.zzy - a.zzy * b.yxx: the three minors of rows a and b. */
static inline __m128 tlas_minors(__m128 a, __m128 b) {
    return _mm_sub_ps(_mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 0, 1)),
                                 _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 2, 2))),
                      _mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 1, 2, 2)),
                                 _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 0, 0, 1))));
}
#else
#define TLAS_SIMD_INVERT 0
#endif

/* The ray in instance i's object space (q->org and q->dir; tmin and tmax are the
 * caller's), its BLAS and its reported id. Returns 0 if the ray skips the
 * instance. The SIMD form is tlas_affine_invert and the two transforms with the
 * same operations in the same order, so stored and borrowed instances see
 * bit-identical rays. */
static inline int tlas_local_ray(const lrt_tlas *t, uint32_t i, uint32_t ray_mask,
                                 const lrt_ray *ray, lrt_ray *q, uint32_t *blas_id,
                                 uint32_t *instance_id) {
#if TLAS_SIMD_INVERT
    if (!t->insts) {
        if (!ray_mask) return 0;
        const lrt_placement *p = &t->places[i];
        const float *m = p->obj2world;
        const __m128 r0 = _mm_loadu_ps(m), r1 = _mm_loadu_ps(m + 4),
                     r2 = _mm_loadu_ps(m + 8);
        __m128 c0 = tlas_minors(r1, r2);
        float k[4];
        _mm_storeu_ps(k, c0);
        const float det = m[0] * k[0] - m[1] * k[1] + m[2] * k[2];
        if (!(fabsf(det) > 1e-20f)) return 0;
        const __m128 inv = _mm_set1_ps(1.0f / det);
        const __m128 pnp = _mm_setr_ps(0.0f, -0.0f, 0.0f, 0.0f);
        const __m128 npn = _mm_setr_ps(-0.0f, 0.0f, -0.0f, 0.0f);
        const __m128 neg = _mm_set1_ps(-0.0f);
        c0 = _mm_mul_ps(_mm_xor_ps(c0, pnp), inv);
        const __m128 c1 = _mm_mul_ps(_mm_xor_ps(tlas_minors(r0, r2), npn), inv);
        const __m128 c2 = _mm_mul_ps(_mm_xor_ps(tlas_minors(r0, r1), pnp), inv);
        const __m128 c3 = _mm_xor_ps(
            _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(m[3])),
                                  _mm_mul_ps(c1, _mm_set1_ps(m[7]))),
                       _mm_mul_ps(c2, _mm_set1_ps(m[11]))),
            neg);
        float o[4], d[4];
        _mm_storeu_ps(o, _mm_add_ps(
            _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(ray->org[0])),
                                  _mm_mul_ps(c1, _mm_set1_ps(ray->org[1]))),
                       _mm_mul_ps(c2, _mm_set1_ps(ray->org[2]))),
            c3));
        _mm_storeu_ps(d, _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(ray->dir[0])),
                       _mm_mul_ps(c1, _mm_set1_ps(ray->dir[1]))),
            _mm_mul_ps(c2, _mm_set1_ps(ray->dir[2]))));
        for (int a = 0; a < 3; a++) {
            q->org[a] = o[a];
            q->dir[a] = d[a];
        }
        *blas_id = p->blas_id;
        *instance_id = i;
        return 1;
    }
#endif
    lrt_instance_int tmp;
    const lrt_instance_int *in = tlas_inst(t, i, &tmp);
    if (in->degenerate || !(in->mask & ray_mask)) return 0;
    tlas_xform_point(in->world2obj, ray->org, q->org);
    tlas_xform_vec(in->world2obj, ray->dir, q->dir);
    *blas_id = in->blas_id;
    *instance_id = in->instance_id;
    return 1;
}

/* One ray against a node's child boxes: hit mask, entry distances in tnear. oL
 * and oH are the origins for the low and high planes. */
static inline unsigned tlas_node_hits(const lrt_bvh4_node *n, const tri_ray_ctx *rc,
                                      const float oL[3], const float oH[3],
                                      float t_best, float tnear[4]) {
#if LRT_TRI_HAS_SSE4
#ifdef LRT_TRI_SLAB_ROBUST
    const float *invd = rc->sinv;
#else
    const float *invd = rc->invd;
#endif
    const __m128 ix = _mm_set1_ps(invd[0]), iy = _mm_set1_ps(invd[1]),
                 iz = _mm_set1_ps(invd[2]);
    const __m128 tlx = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->lo_x), _mm_set1_ps(oL[0])), ix);
    const __m128 thx = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->hi_x), _mm_set1_ps(oH[0])), ix);
    const __m128 tly = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->lo_y), _mm_set1_ps(oL[1])), iy);
    const __m128 thy = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->hi_y), _mm_set1_ps(oH[1])), iy);
    const __m128 tlz = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->lo_z), _mm_set1_ps(oL[2])), iz);
    const __m128 thz = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n->hi_z), _mm_set1_ps(oH[2])), iz);
    const __m128 tn = _mm_max_ps(
        _mm_max_ps(TRI_SLAB_TN_PS(tlx, thx), TRI_SLAB_TN_PS(tly, thy)),
        _mm_max_ps(TRI_SLAB_TN_PS(tlz, thz), _mm_set1_ps(rc->tmin)));
    __m128 tf = _mm_min_ps(_mm_min_ps(_mm_max_ps(tlx, thx), _mm_max_ps(tly, thy)),
                           _mm_min_ps(_mm_max_ps(tlz, thz), _mm_set1_ps(t_best)));
#ifdef LRT_TRI_SLAB_INFLATE
    tf = _mm_mul_ps(tf, _mm_set1_ps(TRI_SLAB_K));
#endif
    _mm_storeu_ps(tnear, tn);
    return (unsigned)_mm_movemask_ps(_mm_cmple_ps(tn, tf)) & ((1u << n->nchildren) - 1u);
#else
    unsigned hits = 0;
    for (int i = 0; i < (int)n->nchildren; i++) {
#ifdef LRT_TRI_LEAF_BOX_EXACT
        if (tlas_slab_dil(n, i, rc, oL, oH, t_best, &tnear[i])) hits |= 1u << i;
#else
        (void)oL;
        (void)oH;
        if (tri_slab_scalar(n->lo_x, n->lo_y, n->lo_z, n->hi_x, n->hi_y, n->hi_z, i, rc,
                            t_best, &tnear[i]))
            hits |= 1u << i;
#endif
    }
    return hits;
#endif
}

/* (Re)build the TLAS BVH over the instances' current world AABBs. Frees any
 * existing nodes/inst_refs first. Returns 0 on success. */
/* Compute world-space AABBs for instances [begin, end) into bc->plo/phi/cen.
 * Each instance writes only its own [i*3, i*3+3) slots, so chunks are
 * independent. Returns the chunk's largest margin coefficient alpha. */
static float tlas_bounds_chunk(const lrt_tlas *t, tri_build_ctx *bc,
                               uint32_t begin, uint32_t end) {
    float alpha_max = 0.0f; /* LEAF_BOX_EXACT: over these instances */
    for (uint32_t i = begin; i < end; i++) {
        lrt_instance_int tmp;
        const lrt_instance_int *in = tlas_inst(t, i, &tmp);
        const float *o2w = t->insts ? in->obj2world : t->places[i].obj2world;
        float wlo[3], whi[3];
        const lrt_tri_scene *bl = t->blas[in->blas_id];
        if (in->degenerate) {
            /* keep it in the tree but with a degenerate box (never matched by
             * the mask check anyway) */
            for (int a = 0; a < 3; a++) {
                wlo[a] = 0.0f;
                whi[a] = 0.0f;
            }
        } else {
            tlas_transform_aabb(o2w, bl->root_lo, bl->root_hi, wlo, whi);
#ifdef LRT_TRI_LEAF_BOX_EXACT
            float alpha, beta; /* needed for the boxes only, so not stored */
            tlas_instance_margin(o2w, in->world2obj, &alpha, &beta);
            if (alpha > alpha_max) alpha_max = alpha;
            for (int a = 0; a < 3; a++) {
                wlo[a] = tri_d2f_down((double)wlo[a] - (double)beta);
                whi[a] = -tri_d2f_down(-((double)whi[a] + (double)beta));
            }
#endif
        }
        for (int a = 0; a < 3; a++) {
            bc->plo[(size_t)i * 3 + a] = wlo[a];
            bc->phi[(size_t)i * 3 + a] = whi[a];
        }
        bc->indices[i] = i;
    }
    return alpha_max;
}

#if LRT_TRI_HAS_THREADS
typedef struct tlas_bounds_job {
    const lrt_tlas *t;
    tri_build_ctx *bc;
    atomic_uint alpha_bits; /* of the largest alpha: floats >= 0 sort as integers */
} tlas_bounds_job;

static void tlas_bounds_pfor(void *arg, unsigned chunk, uint32_t begin,
                             uint32_t end) {
    (void)chunk;
    tlas_bounds_job *j = (tlas_bounds_job *)arg;
    const float alpha = tlas_bounds_chunk(j->t, j->bc, begin, end);
    unsigned bits, cur = atomic_load(&j->alpha_bits);
    memcpy(&bits, &alpha, sizeof(bits));
    while (bits > cur && !atomic_compare_exchange_weak(&j->alpha_bits, &cur, bits)) {}
}
#endif

static int tlas_rebuild(lrt_tlas *t, unsigned num_threads) {
    size_t ninsts = t->ninsts;
    tri_build_ctx bc;
    memset(&bc, 0, sizeof(bc));
    bc.ntris = ninsts;
    bc.max_leaf = 4u;
    bc.block_shift = 2u;
    bc.quality = LRT_TRI_BUILD_DEFAULT;
    if (tri_alloc_boxes_scratch(&bc, ninsts, 0)) return 1;
    float alpha_max = 0.0f;
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && ninsts >= 4096) {
        tlas_bounds_job j;
        j.t = t;
        j.bc = &bc;
        atomic_init(&j.alpha_bits, 0u);
        tri_parallel_for((uint32_t)ninsts, num_threads, tlas_bounds_pfor, &j);
        const unsigned bits = atomic_load(&j.alpha_bits);
        memcpy(&alpha_max, &bits, sizeof(alpha_max));
    } else
#endif
    {
        alpha_max = tlas_bounds_chunk(t, &bc, 0u, (uint32_t)ninsts);
    }
#ifdef LRT_TRI_LEAF_BOX_EXACT
    t->alpha_max = alpha_max;
    t->root_r[0] = t->root_r[1] = t->root_r[2] = 0.0f;
    for (size_t i = 0; i < ninsts; i++) {
        for (int a = 0; a < 3; a++) {
            float r = fabsf(bc.plo[i * 3 + a]);
            if (fabsf(bc.phi[i * 3 + a]) > r) r = fabsf(bc.phi[i * 3 + a]);
            if (r > t->root_r[a]) t->root_r[a] = r;
        }
    }
#endif
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && ninsts >= 4096) {
        bc.par_threads = num_threads;
        bc.par_scratch = (uint32_t *)malloc(ninsts * sizeof(uint32_t));
        if (!bc.par_scratch) bc.par_threads = 0;
    }
#endif
    uint32_t b_root = tri_build_binary(&bc, num_threads);

    /* The collapse reads bnodes and indices only: 32 bytes per instance less
     * while it adds the final nodes. */
    free(bc.plo);
    free(bc.phi);
    free(bc.cen);
    free(bc.par_scratch);
    bc.plo = bc.phi = bc.cen = NULL;
    bc.par_scratch = NULL;
    tri_aligned_free(t->nodes);
    free(t->inst_refs);
    t->nodes = NULL;
    t->inst_refs = NULL;
    t->node_count = 0;
    t->inst_ref_count = 0;

    uint32_t node_cap = (uint32_t)ninsts;
    if (node_cap < 1) node_cap = 1;
    t->nodes =
        (lrt_bvh4_node *)tri_aligned_alloc(64, (size_t)node_cap * sizeof(lrt_bvh4_node));
    t->inst_refs = (uint32_t *)malloc((size_t)ninsts * sizeof(uint32_t));
    int failed = bc.failed || !t->nodes || !t->inst_refs;
    if (!failed) {
        t->node_cap = node_cap;
        t->inst_ref_cap = (uint32_t)ninsts;
        tlas_collapse_ctx cc;
        memset(&cc, 0, sizeof(cc));
        cc.t = t;
        cc.bc = &bc;
        cc.node_cap = node_cap;
        cc.ref_cap = (uint32_t)ninsts;
        const tri_bnode *rootn = &bc.bnodes[b_root];
        if (rootn->count > 0) {
            t->root = tlas_emit_leaf(&cc, rootn);
        } else {
            t->root = tlas_collapse(&cc, b_root);
        }
        failed = cc.failed;
    }
    tri_free_aabb_scratch(&bc);
    return failed;
}

/* Fill t->insts[begin, end) from insts[]; returns 1 if any instance references
 * a missing (out-of-range or NULL) BLAS. Per-instance work (a 3x4 affine copy +
 * matrix inversion) is independent and indexed by i, so chunks never collide. */
static int tlas_fill_chunk(lrt_tlas *t, const lrt_instance *insts,
                           uint32_t begin, uint32_t end) {
    int bad = 0;
    for (uint32_t i = begin; i < end; i++) {
        lrt_instance_int *in = &t->insts[i];
        /* Reject an instance that references a missing (out-of-range or NULL)
         * BLAS. NULL entries that no instance references are allowed: the build
         * and traversal only ever touch t->blas[in->blas_id] for live
         * instances, so callers may pass a sparse blas[] array (e.g. with empty
         * prototype slots) without compacting + remapping it first. */
        if (insts[i].blas_id >= t->nblas || !t->blas[insts[i].blas_id]) {
            bad = 1;
            continue;
        }
        memcpy(in->obj2world, insts[i].obj2world, sizeof(in->obj2world));
        in->blas_id = insts[i].blas_id;
        in->instance_id = insts[i].instance_id;
        in->mask = insts[i].mask;
        in->degenerate = tlas_affine_invert(in->obj2world, in->world2obj) ? 0u : 1u;
    }
    return bad;
}

#if LRT_TRI_HAS_THREADS
typedef struct tlas_fill_job {
    lrt_tlas *t;
    const lrt_instance *insts;
    atomic_int bad;
} tlas_fill_job;

static void tlas_fill_pfor(void *arg, unsigned chunk, uint32_t begin,
                           uint32_t end) {
    (void)chunk;
    tlas_fill_job *j = (tlas_fill_job *)arg;
    if (tlas_fill_chunk(j->t, j->insts, begin, end))
        atomic_store_explicit(&j->bad, 1, memory_order_relaxed);
}
#endif

static int tlas_fill_instances(lrt_tlas *t, const lrt_instance *insts,
                               size_t ninsts, unsigned num_threads) {
#if LRT_TRI_HAS_THREADS
    if (num_threads > 1 && ninsts >= 4096) {
        tlas_fill_job j;
        j.t = t;
        j.insts = insts;
        atomic_init(&j.bad, 0);
        tri_parallel_for((uint32_t)ninsts, num_threads, tlas_fill_pfor, &j);
        return atomic_load(&j.bad);
    }
#else
    (void)num_threads;
#endif
    return tlas_fill_chunk(t, insts, 0u, (uint32_t)ninsts);
}

lrt_tlas *lrt_tlas_build(lrt_tri_scene *const *blas, size_t nblas,
                         const lrt_instance *insts, size_t ninsts,
                         const lrt_tri_build_options *opts, lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    if (!blas || nblas == 0 || !insts || ninsts == 0 || ninsts > 0x07FFFFFFu) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    /* Individual blas[] entries may be NULL as long as no instance references
     * them (validated per-instance in tlas_fill_instances). This lets callers
     * pass a sparse BLAS array without compacting it. */
    unsigned num_threads = (opts && opts->num_threads) ? opts->num_threads : 1u;
    lrt_tlas *t = (lrt_tlas *)calloc(1, sizeof(lrt_tlas));
    if (!t) {
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    t->nblas = nblas;
    t->ninsts = ninsts;
    t->blas = (lrt_tri_scene **)malloc(nblas * sizeof(lrt_tri_scene *));
    t->insts = (lrt_instance_int *)malloc(ninsts * sizeof(lrt_instance_int));
    if (!t->blas || !t->insts) {
        free(t->blas);
        free(t->insts);
        free(t);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    memcpy(t->blas, blas, nblas * sizeof(lrt_tri_scene *));
    if (tlas_fill_instances(t, insts, ninsts, num_threads)) {
        free(t->insts);
        free(t);
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    if (tlas_rebuild(t, num_threads)) {
        lrt_tlas_free(t);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    return t;
}

lrt_tlas *lrt_tlas_build_placements(lrt_tri_scene *const *blas, size_t nblas,
                                    const lrt_placement *placements, size_t n,
                                    const lrt_tri_build_options *opts,
                                    lrt_result *err) {
    tri_set_err(err, LRT_RESULT_OK);
    int bad = !blas || nblas == 0 || !placements || n == 0 || n > 0x07FFFFFFu;
    for (size_t i = 0; !bad && i < n; i++)
        bad = placements[i].blas_id >= nblas || !blas[placements[i].blas_id];
    if (bad) {
        tri_set_err(err, LRT_RESULT_INVALID_ARGUMENT);
        return NULL;
    }
    lrt_tlas *t = (lrt_tlas *)calloc(1, sizeof(lrt_tlas));
    if (t) {
        t->nblas = nblas;
        t->ninsts = n;
        t->places = placements;
        t->blas = (lrt_tri_scene **)malloc(nblas * sizeof(lrt_tri_scene *));
        if (t->blas) memcpy(t->blas, blas, nblas * sizeof(lrt_tri_scene *));
    }
    if (!t || !t->blas ||
        tlas_rebuild(t, opts && opts->num_threads ? opts->num_threads : 1u)) {
        lrt_tlas_free(t);
        tri_set_err(err, LRT_RESULT_OUT_OF_MEMORY);
        return NULL;
    }
    return t;
}

void lrt_tlas_memory(const lrt_tlas *t, size_t *nodes, size_t *instances) {
    if (nodes) *nodes = t ? (size_t)t->node_count * sizeof(lrt_bvh4_node) : 0;
    if (instances)
        *instances = t ? (size_t)t->inst_ref_count * sizeof(uint32_t) +
                             (t->insts ? t->ninsts * sizeof(lrt_instance_int) : 0u)
                       : 0;
}

void lrt_tlas_free(lrt_tlas *t) {
    if (!t) return;
    tri_aligned_free(t->nodes);
    free(t->inst_refs);
    free(t->insts);
    free(t->blas); /* the pointer-array copy; the BLAS scenes are not owned */
    free(t);
}

lrt_result lrt_tlas_refit(lrt_tlas *t, const lrt_instance *insts,
                          size_t ninsts) {
    if (!t || !t->insts || !insts || ninsts != t->ninsts) return LRT_RESULT_INVALID_ARGUMENT;
    if (tlas_fill_instances(t, insts, ninsts, 1u)) return LRT_RESULT_INVALID_ARGUMENT;
    return tlas_rebuild(t, 1u) ? LRT_RESULT_OUT_OF_MEMORY : LRT_RESULT_OK;
}

static inline int tlas_closest(const lrt_tlas *t, const lrt_ray *ray,
                               uint32_t ray_mask, lrt_tlas_instance_fn fn,
                               void *user, lrt_tlas_hit *hit) {
    if (!t || !ray) {
        if (hit) hit->prim_id = LRT_TRI_NO_HIT;
        return 0;
    }
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_LEAF_BOX_EXACT
    tlas_dil dl;
    tlas_dil_setup(t, ray, &dl);
    float dL[3], dH[3], dm_best = ray->tmax;
    tlas_dil_origins(&dl, ray, ray->tmax, dL, dH);
#else
    const float *dL = rc.org, *dH = rc.org;
#endif
    float best_t = ray->tmax, best_u = 0.0f, best_v = 0.0f;
    uint32_t best_prim = LRT_TRI_NO_HIT, best_inst = LRT_TRI_NO_HIT;
    tri_stack_entry stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp].ref = t->root;
    stack[sp].tnear = rc.tmin;
    sp++;
    while (sp > 0) {
        tri_stack_entry e = stack[--sp];
        if (e.tnear >= best_t) continue;
        if (TRI_REF_IS_LEAF(e.ref)) {
            uint32_t first = TRI_REF_BLOCK(e.ref), count = TRI_REF_NBLOCKS(e.ref);
            for (uint32_t k = 0; k < count; k++) {
                lrt_ray q;
                uint32_t blas_id, instance_id;
                if (!tlas_local_ray(t, t->inst_refs[first + k], ray_mask, ray, &q, &blas_id,
                                    &instance_id))
                    continue;
                q.tmin = ray->tmin;
                q.tmax = best_t;
                lrt_hit lh;
                if ((fn ? fn(user, instance_id, blas_id,
                            t->blas[blas_id], &q, &lh)
                       : lrt_tri_intersect1(t->blas[blas_id], &q, &lh)) &&
                    lh.t < best_t) {
                    best_t = lh.t;
                    best_u = lh.u;
                    best_v = lh.v;
                    best_prim = lh.prim_id;
                    best_inst = instance_id;
                }
            }
            continue;
        }
        const lrt_bvh4_node *n = &t->nodes[TRI_REF_NODE(e.ref)];
        uint32_t hit_ref[4];
        float hit_tnear[4], child_tnear[4];
#ifdef LRT_TRI_LEAF_BOX_EXACT
        if (best_t != dm_best) {
            tlas_dil_origins(&dl, ray, best_t, dL, dH);
            dm_best = best_t;
        }
#endif
        int nhit = 0;
        for (unsigned hits = tlas_node_hits(n, &rc, dL, dH, best_t, child_tnear); hits;
             hits &= hits - 1u) {
            int i = lrt_ctz(hits), j = nhit++;
            float tnear = child_tnear[i];
            while (j > 0 && hit_tnear[j - 1] > tnear) {
                hit_tnear[j] = hit_tnear[j - 1];
                hit_ref[j] = hit_ref[j - 1];
                j--;
            }
            hit_tnear[j] = tnear;
            hit_ref[j] = n->child[i];
        }
        for (int i = nhit - 1; i >= 0; i--) {
            stack[sp].ref = hit_ref[i];
            stack[sp].tnear = hit_tnear[i];
            sp++;
        }
    }
    if (hit) {
        hit->t = best_prim != LRT_TRI_NO_HIT ? best_t : 0.0f;
        hit->u = best_u;
        hit->v = best_v;
        hit->prim_id = best_prim;
        hit->inst_id = best_inst;
    }
    return best_prim != LRT_TRI_NO_HIT;
}

int lrt_tlas_intersect1(const lrt_tlas *t, const lrt_ray *ray, uint32_t ray_mask,
                        lrt_tlas_hit *hit) {
    return tlas_closest(t, ray, ray_mask, NULL, NULL, hit);
}

int lrt_tlas_intersect1_with(const lrt_tlas *t, const lrt_ray *ray,
                             uint32_t ray_mask, lrt_tlas_instance_fn fn,
                             void *user, lrt_tlas_hit *hit) {
    return tlas_closest(t, ray, ray_mask, fn, user, hit);
}

int lrt_tlas_occluded1(const lrt_tlas *t, const lrt_ray *ray, uint32_t ray_mask) {
    if (!t || !ray) return 0;
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
#ifdef LRT_TRI_LEAF_BOX_EXACT
    tlas_dil dl;
    tlas_dil_setup(t, ray, &dl);
    float dL[3], dH[3];
    tlas_dil_origins(&dl, ray, ray->tmax, dL, dH);
#else
    const float *dL = rc.org, *dH = rc.org;
#endif
    const float t_max = ray->tmax;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = t->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t first = TRI_REF_BLOCK(ref), count = TRI_REF_NBLOCKS(ref);
            for (uint32_t k = 0; k < count; k++) {
                lrt_ray q;
                uint32_t blas_id, instance_id;
                if (!tlas_local_ray(t, t->inst_refs[first + k], ray_mask, ray, &q, &blas_id,
                                    &instance_id))
                    continue;
                q.tmin = ray->tmin;
                q.tmax = t_max;
                if (lrt_tri_occluded1(t->blas[blas_id], &q)) return 1;
            }
            continue;
        }
        const lrt_bvh4_node *n = &t->nodes[TRI_REF_NODE(ref)];
        float tnear[4];
        for (unsigned hits = tlas_node_hits(n, &rc, dL, dH, t_max, tnear); hits;
             hits &= hits - 1u)
            if (sp < TRI_STACK_SIZE) stack[sp++] = n->child[lrt_ctz(hits)];
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Coherent ray packets (Ray4/Ray8) and the any-hit filter variant.
 * ------------------------------------------------------------------------ */

/* Any-hit with a user accept/reject filter; scalar so the indirect call does
 * not poison the SIMD any-hit early-out. Triangle scenes only. */
int lrt_tri_occluded1_filtered(const lrt_tri_scene *s, const lrt_ray *ray,
                               lrt_anyhit_filter filter, void *user) {
    if (!s || !ray) return 0;
    if (!filter || s->prim_kind != TRI_PRIM_TRI) return lrt_tri_occluded1(s, ray);
    tri_ray_ctx rc;
    tri_ray_setup(ray, &rc);
    const float t_max = ray->tmax;
    const int width = s->layout;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float t, u, v;
                    if (tri_isect_lane_s(s, f, width, lane, &rc, t_max, &t, &u, &v) &&
                        filter(user, ids[lane], t, u, v))
                        return 1;
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        for (int i = 0; i < nv.n && sp < TRI_STACK_SIZE; i++) {
            float tnear;
            if (tri_slab_scalar(nv.lo_x, nv.lo_y, nv.lo_z, nv.hi_x, nv.hi_y,
                                nv.hi_z, i, &rc, t_max, &tnear))
                stack[sp++] = nv.child[i];
        }
    }
    return 0;
}

#if LRT_TRI_HAS_SSE4
/* SoA 4-ray packet (lane = ray). */
typedef struct tri_packet4 {
    __m128 orgx, orgy, orgz;
    __m128 invdx, invdy, invdz;
    __m128 dirx, diry, dirz;
    __m128 tmin;
} tri_packet4;

static void tri_packet4_setup(const float *orgx, const float *orgy,
                              const float *orgz, const float *dirx,
                              const float *diry, const float *dirz,
                              const float *tmin, tri_packet4 *p) {
    _Alignas(16) float ox[4], oy[4], oz[4], ix[4], iy[4], iz[4], dx[4], dy[4],
        dz[4], tn[4];
    for (int k = 0; k < 4; k++) {
        lrt_ray rr = {{orgx[k], orgy[k], orgz[k]},
                      tmin[k],
                      {dirx[k], diry[k], dirz[k]},
                      0.0f};
        tri_ray_ctx rc;
        tri_ray_setup(&rr, &rc);
        ox[k] = rc.org[0]; oy[k] = rc.org[1]; oz[k] = rc.org[2];
        ix[k] = rc.invd[0]; iy[k] = rc.invd[1]; iz[k] = rc.invd[2];
        dx[k] = rc.dir[0]; dy[k] = rc.dir[1]; dz[k] = rc.dir[2];
        tn[k] = rc.tmin;
    }
    p->orgx = _mm_load_ps(ox); p->orgy = _mm_load_ps(oy); p->orgz = _mm_load_ps(oz);
    p->invdx = _mm_load_ps(ix); p->invdy = _mm_load_ps(iy); p->invdz = _mm_load_ps(iz);
    p->dirx = _mm_load_ps(dx); p->diry = _mm_load_ps(dy); p->dirz = _mm_load_ps(dz);
    p->tmin = _mm_load_ps(tn);
}

/* Mask of packet rays whose interval enters the scalar box [lo,hi], within
 * per-ray tmax4. */
static inline __m128 tri_packet4_slab(const tri_packet4 *p, float lo_x,
                                      float lo_y, float lo_z, float hi_x,
                                      float hi_y, float hi_z, __m128 tmax4) {
    __m128 tlx = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(lo_x), p->orgx), p->invdx);
    __m128 thx = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(hi_x), p->orgx), p->invdx);
    __m128 tly = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(lo_y), p->orgy), p->invdy);
    __m128 thy = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(hi_y), p->orgy), p->invdy);
    __m128 tlz = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(lo_z), p->orgz), p->invdz);
    __m128 thz = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(hi_z), p->orgz), p->invdz);
    __m128 tnear = _mm_max_ps(
        _mm_max_ps(_mm_min_ps(tlx, thx), _mm_min_ps(tly, thy)),
        _mm_max_ps(_mm_min_ps(tlz, thz), p->tmin));
    __m128 tfar = _mm_min_ps(
        _mm_min_ps(_mm_max_ps(tlx, thx), _mm_max_ps(tly, thy)),
        _mm_min_ps(_mm_max_ps(tlz, thz), tmax4));
#ifdef LRT_TRI_SLAB_INFLATE
    tfar = _mm_mul_ps(tfar, _mm_set1_ps(TRI_SLAB_K));
#endif
    return _mm_cmple_ps(tnear, tfar);
}

/* Packet vs one triangle (scalar v0/e1/e2 broadcast). Returns the valid mask
 * and writes t/u/v for hit lanes. */
static inline __m128 tri_packet4_tri(const tri_packet4 *p, const float v0[3],
                                     const float e1[3], const float e2[3],
                                     __m128 tmax4, __m128 *t_out, __m128 *u_out,
                                     __m128 *v_out) {
    __m128 e1x = _mm_set1_ps(e1[0]), e1y = _mm_set1_ps(e1[1]), e1z = _mm_set1_ps(e1[2]);
    __m128 e2x = _mm_set1_ps(e2[0]), e2y = _mm_set1_ps(e2[1]), e2z = _mm_set1_ps(e2[2]);
    __m128 px = _mm_sub_ps(_mm_mul_ps(p->diry, e2z), _mm_mul_ps(p->dirz, e2y));
    __m128 py = _mm_sub_ps(_mm_mul_ps(p->dirz, e2x), _mm_mul_ps(p->dirx, e2z));
    __m128 pz = _mm_sub_ps(_mm_mul_ps(p->dirx, e2y), _mm_mul_ps(p->diry, e2x));
    __m128 det = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e1x, px), _mm_mul_ps(e1y, py)),
                            _mm_mul_ps(e1z, pz));
    __m128 valid = tri_isect_det_parallel4(e1x, e1y, e1z, e2x, e2y, e2z, det);
    __m128 inv_det = _mm_div_ps(_mm_set1_ps(1.0f), det);
    __m128 tvx = _mm_sub_ps(p->orgx, _mm_set1_ps(v0[0]));
    __m128 tvy = _mm_sub_ps(p->orgy, _mm_set1_ps(v0[1]));
    __m128 tvz = _mm_sub_ps(p->orgz, _mm_set1_ps(v0[2]));
    __m128 u = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(tvx, px), _mm_mul_ps(tvy, py)),
                   _mm_mul_ps(tvz, pz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(u, _mm_setzero_ps()),
                                         _mm_cmple_ps(u, _mm_set1_ps(1.0f))));
    __m128 qx = _mm_sub_ps(_mm_mul_ps(tvy, e1z), _mm_mul_ps(tvz, e1y));
    __m128 qy = _mm_sub_ps(_mm_mul_ps(tvz, e1x), _mm_mul_ps(tvx, e1z));
    __m128 qz = _mm_sub_ps(_mm_mul_ps(tvx, e1y), _mm_mul_ps(tvy, e1x));
    __m128 v = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(p->dirx, qx), _mm_mul_ps(p->diry, qy)),
                   _mm_mul_ps(p->dirz, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(v, _mm_setzero_ps()),
                                         _mm_cmple_ps(_mm_add_ps(u, v),
                                                      _mm_set1_ps(1.0f))));
    __m128 t = _mm_mul_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(e2x, qx), _mm_mul_ps(e2y, qy)),
                   _mm_mul_ps(e2z, qz)),
        inv_det);
    valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(t, p->tmin),
                                         _mm_cmplt_ps(t, tmax4)));
    *t_out = t;
    *u_out = u;
    *v_out = v;
    return valid;
}

static void tri_intersect4_sse(const lrt_tri_scene *s, const lrt_ray4 *r,
                               lrt_hit4 *h) {
    tri_packet4 p;
    tri_packet4_setup(r->orgx, r->orgy, r->orgz, r->dirx, r->diry, r->dirz,
                      r->tmin, &p);
    __m128 best_t = _mm_loadu_ps(r->tmax);
    __m128 best_u = _mm_setzero_ps(), best_v = _mm_setzero_ps();
    uint32_t best_prim[4] = {LRT_TRI_NO_HIT, LRT_TRI_NO_HIT, LRT_TRI_NO_HIT,
                             LRT_TRI_NO_HIT};
    const int width = s->layout;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float v0[3], e1[3], e2[3];
                    for (int a = 0; a < 3; a++) {
                        v0[a] = f[a * width + lane];
                        e1[a] = f[(3 + a) * width + lane];
                        e2[a] = f[(6 + a) * width + lane];
                    }
                    __m128 tt, uu, vv;
                    __m128 m = tri_packet4_tri(&p, v0, e1, e2, best_t, &tt, &uu,
                                               &vv);
                    __m128 closer = _mm_and_ps(m, _mm_cmplt_ps(tt, best_t));
                    int cm = _mm_movemask_ps(closer);
                    if (cm) {
                        best_t = _mm_blendv_ps(best_t, tt, closer);
                        best_u = _mm_blendv_ps(best_u, uu, closer);
                        best_v = _mm_blendv_ps(best_v, vv, closer);
                        while (cm) {
                            int l = lrt_ctz((unsigned)cm);
                            cm &= cm - 1;
                            best_prim[l] = ids[lane];
                        }
                    }
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        for (int i = 0; i < nv.n && sp < TRI_STACK_SIZE; i++) {
            __m128 m = tri_packet4_slab(&p, nv.lo_x[i], nv.lo_y[i], nv.lo_z[i],
                                        nv.hi_x[i], nv.hi_y[i], nv.hi_z[i],
                                        best_t);
            if (_mm_movemask_ps(m)) stack[sp++] = nv.child[i];
        }
    }
    _mm_storeu_ps(h->t, best_t);
    _mm_storeu_ps(h->u, best_u);
    _mm_storeu_ps(h->v, best_v);
    for (int k = 0; k < 4; k++) {
        h->prim_id[k] = best_prim[k];
        if (best_prim[k] == LRT_TRI_NO_HIT) h->t[k] = 0.0f;
    }
}

static void tri_occluded4_sse(const lrt_tri_scene *s, const lrt_ray4 *r,
                              uint8_t occ[4]) {
    tri_packet4 p;
    tri_packet4_setup(r->orgx, r->orgy, r->orgz, r->dirx, r->diry, r->dirz,
                      r->tmin, &p);
    __m128 tmax4 = _mm_loadu_ps(r->tmax);
    int active = _mm_movemask_ps(_mm_cmplt_ps(p.tmin, tmax4));
    occ[0] = occ[1] = occ[2] = occ[3] = 0;
    const int width = s->layout;
    uint32_t stack[TRI_STACK_SIZE];
    int sp = 0;
    stack[sp++] = s->root;
    while (sp > 0 && active) {
        uint32_t ref = stack[--sp];
        if (TRI_REF_IS_LEAF(ref)) {
            uint32_t blk0 = TRI_REF_BLOCK(ref), nblk = TRI_REF_NBLOCKS(ref);
            for (uint32_t b = 0; b < nblk && active; b++) {
                const float *f = tri_block_floats(s->blocks, blk0 + b, width);
                const uint32_t *ids = (const uint32_t *)(f + 9 * width);
                for (int lane = 0; lane < width; lane++) {
                    if (ids[lane] == LRT_TRI_NO_HIT) continue;
                    float v0[3], e1[3], e2[3];
                    for (int a = 0; a < 3; a++) {
                        v0[a] = f[a * width + lane];
                        e1[a] = f[(3 + a) * width + lane];
                        e2[a] = f[(6 + a) * width + lane];
                    }
                    __m128 tt, uu, vv;
                    __m128 m = tri_packet4_tri(&p, v0, e1, e2, tmax4, &tt, &uu,
                                               &vv);
                    int hm = _mm_movemask_ps(m) & active;
                    if (hm) {
                        for (int k = 0; k < 4; k++)
                            if (hm & (1 << k)) occ[k] = 1;
                        active &= ~hm;
                        if (!active) break;
                    }
                }
            }
            continue;
        }
        float dec[48];
        tri_node_view nv;
        tri_node_load(s, ref, dec, &nv);
        for (int i = 0; i < nv.n && sp < TRI_STACK_SIZE; i++) {
            __m128 m = tri_packet4_slab(&p, nv.lo_x[i], nv.lo_y[i], nv.lo_z[i],
                                        nv.hi_x[i], nv.hi_y[i], nv.hi_z[i],
                                        tmax4);
            if (_mm_movemask_ps(m) & active) stack[sp++] = nv.child[i];
        }
    }
}
#endif /* LRT_TRI_HAS_SSE4 */

void lrt_tri_intersect4(const lrt_tri_scene *s, const lrt_ray4 *r,
                        lrt_hit4 *h) {
    if (!s || !r || !h) return;
#if LRT_TRI_HAS_SSE4 && !defined(LRT_TRI_EXACT_NEAREST) /* packets prune by best */
    /* The packet kernel runs Moller-Trumbore on the edge blocks; a watertight
     * scene (exact vertices) runs per ray so every query uses the watertight leaf. */
    if (s->prim_kind == TRI_PRIM_TRI
#ifdef LRT_TRI_WATERTIGHT_TRI
        && !s->wblk
#endif
    ) {
        tri_intersect4_sse(s, r, h);
        return;
    }
#endif
    for (int k = 0; k < 4; k++) {
        lrt_ray rr = {{r->orgx[k], r->orgy[k], r->orgz[k]},
                      r->tmin[k],
                      {r->dirx[k], r->diry[k], r->dirz[k]},
                      r->tmax[k]};
        lrt_hit hit;
        lrt_tri_intersect1(s, &rr, &hit);
        h->t[k] = hit.t;
        h->u[k] = hit.u;
        h->v[k] = hit.v;
        h->prim_id[k] = hit.prim_id;
    }
}

void lrt_tri_occluded4(const lrt_tri_scene *s, const lrt_ray4 *r,
                       uint8_t occ[4]) {
    if (!s || !r || !occ) return;
#if LRT_TRI_HAS_SSE4
    /* The packet kernel runs Moller-Trumbore on the edge blocks; a watertight
     * scene (exact vertices) runs per ray so every query uses the watertight leaf. */
    if (s->prim_kind == TRI_PRIM_TRI
#ifdef LRT_TRI_WATERTIGHT_TRI
        && !s->wblk
#endif
    ) {
        tri_occluded4_sse(s, r, occ);
        return;
    }
#endif
    for (int k = 0; k < 4; k++) {
        lrt_ray rr = {{r->orgx[k], r->orgy[k], r->orgz[k]},
                      r->tmin[k],
                      {r->dirx[k], r->diry[k], r->dirz[k]},
                      r->tmax[k]};
        occ[k] = (uint8_t)lrt_tri_occluded1(s, &rr);
    }
}

/* 8-wide packets run as two 4-wide sub-packets (keeps one kernel; coherent
 * benefit applies per half). */
static void tri_ray8_half(const lrt_ray8 *r, int o, lrt_ray4 *out) {
    for (int k = 0; k < 4; k++) {
        out->orgx[k] = r->orgx[o + k]; out->orgy[k] = r->orgy[o + k];
        out->orgz[k] = r->orgz[o + k]; out->dirx[k] = r->dirx[o + k];
        out->diry[k] = r->diry[o + k]; out->dirz[k] = r->dirz[o + k];
        out->tmin[k] = r->tmin[o + k]; out->tmax[k] = r->tmax[o + k];
    }
}

void lrt_tri_intersect8(const lrt_tri_scene *s, const lrt_ray8 *r,
                        lrt_hit8 *h) {
    if (!s || !r || !h) return;
    for (int o = 0; o < 8; o += 4) {
        lrt_ray4 r4;
        lrt_hit4 h4;
        tri_ray8_half(r, o, &r4);
        lrt_tri_intersect4(s, &r4, &h4);
        for (int k = 0; k < 4; k++) {
            h->t[o + k] = h4.t[k]; h->u[o + k] = h4.u[k]; h->v[o + k] = h4.v[k];
            h->prim_id[o + k] = h4.prim_id[k];
        }
    }
}

void lrt_tri_occluded8(const lrt_tri_scene *s, const lrt_ray8 *r,
                       uint8_t occ[8]) {
    if (!s || !r || !occ) return;
    for (int o = 0; o < 8; o += 4) {
        lrt_ray4 r4;
        uint8_t o4[4];
        tri_ray8_half(r, o, &r4);
        lrt_tri_occluded4(s, &r4, o4);
        for (int k = 0; k < 4; k++) occ[o + k] = o4[k];
    }
}
